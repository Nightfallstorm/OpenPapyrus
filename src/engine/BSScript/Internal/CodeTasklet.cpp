#include "CodeTasklet.h"

#include "VirtualMachine.h"
#include "profile/Control.h"
#include "profile/StackAccess.h"
#include "profile/Checked.h"
#include "engine/TLSTaskFlagGuard.h"
#include "engine/BSScript/Util.h"

#include <optional>

#undef GetObject

namespace
{
	using namespace RE;

	// Engine 0x127EFE0. Zero means equal. Ints return the wrapping difference (ordering overflows, vanilla), bools and objects return 0 or -1
	// DO NOT SUBSTITUTE FOR VARIABLE COMPARISON OPERATORS! The Variable operators use strict pointer equality, while the engine version
	// considers two different objects pointing to the same handle "equal", alongside some other equality quirks
	std::int32_t CompareVariables(const BSScript::Variable& left, const BSScript::Variable& right)
	{
		assert(left.GetType() == right.GetType());
		using namespace RE::BSScript;

		switch (left.GetType().GetUnmangledRawType()) {
		case TypeInfo::RawType::kObject:
		{
			const auto leftObject = left.GetObject();
			const auto rightObject = right.GetObject();

			if (leftObject == rightObject) {
				return 0;
			}
			if (leftObject == nullptr || rightObject == nullptr) {
				return -1;
			}

			// HaveSameNonemptyHandle: two objects with an empty handle (script-only) are NOT the same object
			const auto handle = leftObject->GetHandle();
			return handle == rightObject->GetHandle() && handle != IObjectHandlePolicy::GetHandlePolicy()->EmptyHandle() ? 0 : -1;
		}
		case TypeInfo::RawType::kString:
			return _stricmp(left.GetString().data(), right.GetString().data());
		case TypeInfo::RawType::kInt:
			return static_cast<std::int32_t>(static_cast<std::uint32_t>(left.GetSInt()) - static_cast<std::uint32_t>(right.GetSInt()));
		case TypeInfo::RawType::kFloat:
		{
			const float difference = left.GetFloat() - right.GetFloat();
			if (!(std::fabs(difference) <= Engine::BSScript::FLOAT_MINIMUM)) {
				return difference < 0.0f ? -1 : 1;
			}
			return 0;
		}
		case TypeInfo::RawType::kBool:
			return left.GetBool() == right.GetBool() ? 0 : -1;
		case TypeInfo::RawType::kObjectArray:
		case TypeInfo::RawType::kStringArray:
		case TypeInfo::RawType::kIntArray:
		case TypeInfo::RawType::kFloatArray:
		case TypeInfo::RawType::kBoolArray:
		{
			const auto leftArray = left.GetArray();
			const auto rightArray = right.GetArray();

			// a null array equals an empty one; null against a non-empty array differs
			if (leftArray == nullptr) {
				return rightArray != nullptr && rightArray->size() > 0 ? -1 : 0;
			}
			if (rightArray == nullptr) {
				return leftArray->size() > 0 ? -1 : 0;
			}
			if (leftArray->size() != rightArray->size()) {
				return -1;
			}

			// DIVERGENCE: Lock in address order, so `a == b` and `b == a` on two stacks cannot deadlock
			const bool      leftFirst = std::less{}(leftArray.get(), rightArray.get());
			BSSpinLockGuard firstGuard((leftFirst ? leftArray : rightArray)->getLock());
			BSSpinLockGuard secondGuard((leftFirst ? rightArray : leftArray)->getLock());

			std::int32_t result = 0;
			for (std::uint32_t i = 0; i < leftArray->size() && result == 0; ++i) {
				result = CompareVariables((*leftArray)[i], (*rightArray)[i]);
			}
			return result;
		}
		default: // None, none-array: nothing to compare
			return 0;
		}
	}

	bool VariableHasNoObjectPtr(const BSScript::Variable& a_variable)
	{
		if (a_variable.IsNoneObject()) {
			return true;
		}
		if (a_variable.IsObject()) {
			return a_variable.GetObject() == nullptr;
		}
		if (a_variable.IsArray()) {
			return a_variable.GetArray() == nullptr;
		}
		return false;
	}

	constexpr auto MEMBER_SELF_INDEX = 0;
	constexpr auto MEMBER_STATE_INDEX = 1;
	const BSFixedString MEMBER_SELF = "self";
	const BSFixedString MEMBER_STATE = "::State";
}

namespace Engine::BSScript::Internal
{
	constexpr auto MAX_INSTRUCTIONS_PER_PROCESS = 100;

	CodeTasklet::CodeTasklet(Stack* a_stack, VirtualMachine* a_vm, ErrorLogger* a_errorLogger) :
		stack(a_stack), vm(a_vm), errorLogger(a_errorLogger)
	{
		resumeReason = ResumeReason::kInitialStart;
		a_stack->owningTasklet = BSTSmartPointer(reinterpret_cast<RE::BSScript::Internal::CodeTasklet*>(this));
	}

	bool CodeTasklet::GetFunctionCallInfo(CallType& a_callType, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_objType, BSFixedString& a_name, RE::BSScript::Variable& a_obj, BSScrapArray<RE::BSScript::Variable>& a_arg) const
	{
		if (topFrame->instructionPointer >= instructionDataBitCount) {
			return false;
		}

		BSBitReader instructionReader(instructionDataStart, topFrame->instructionPointer);

		const auto opCode = static_cast<OpCode>(instructionReader.readRawBits(6));

		ByteCode::Argument nameArg{};
		ByteCode::Argument secondArg{};

		// Only set to true once the operands have actually been read. A failed read must not report success: a call to a missing
		// class would otherwise return true with a null a_objType and an unread name
		bool          result = false;
		bool          skipArgRead = true;
		std::uint32_t argCount = 0;

		// Shared by CALLMETHOD / PROPGET / PROPSET: both operands must read, then the object is resolved.
		// A failed ConvertArgumentToVariable does not change the result (a None self is handled by AttemptFunctionCall)
		const auto readNameAndObject = [&] {
			if (nameArg.ReadFromBitStream(instructionReader, localVarBitCount, memberVarBitCount) &&
			    secondArg.ReadFromBitStream(instructionReader, localVarBitCount, memberVarBitCount)) {
				result = true;
				if (ConvertArgumentToVariable(secondArg, a_obj) && a_obj.IsObject() && a_obj.GetObject() != nullptr) {
					a_objType = a_obj.GetObject()->type;
				}
			}
		};

		switch (opCode) {
		case OpCode::kCALLMETHOD:
		{
			argCount = static_cast<std::uint32_t>(instructionReader.readRawBits(9));
			a_callType = CallType::kMember;
			readNameAndObject();
			break;
		}
		case OpCode::kCALLPARENT:
		{
			argCount = static_cast<std::uint32_t>(instructionReader.readRawBits(9));
			a_callType = CallType::kMember;
			result = nameArg.ReadFromBitStream(instructionReader, localVarBitCount, memberVarBitCount);
			a_obj = topFrame->self;
			a_objType = topFrame->owningObjectType;
			a_objType = a_objType->parentTypeInfo;
			break;
		}
		case OpCode::kCALLSTATIC:
		{
			argCount = static_cast<std::uint32_t>(instructionReader.readRawBits(9));
			a_callType = CallType::kStatic;
			a_obj = Variable();

			if (secondArg.ReadFromBitStream(instructionReader, localVarBitCount, memberVarBitCount)) {
				// GetStringLiteral: the class name only counts when the operand is a string literal
				const BSFixedString className = secondArg.IsString() ? secondArg.GetString() : BSFixedString("");

				// The name is only read when the class resolves; a missing class leaves the result false
				if (vm->GetScriptObjectType1(className, a_objType)) {
					result = nameArg.ReadFromBitStream(instructionReader, localVarBitCount, memberVarBitCount);
				}
			}
			break;
		}
		case OpCode::kPROPGET:
		{
			a_callType = CallType::kGetter;
			readNameAndObject();
			break;
		}
		case OpCode::kPROPSET:
		{
			argCount = 1;
			skipArgRead = false;
			a_callType = CallType::kSetter;
			readNameAndObject();
			break;
		}
		default:
		{
			return false;
		}
		}

		if (result) {
			if (skipArgRead) {
				ByteCode::Argument::SkipFromBitStream(instructionReader, localVarBitCount, memberVarBitCount);
			}
			TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk17);
			a_name = nameArg.IsString() ? nameArg.GetString() : BSFixedString(""); // GetStringLiteral
			a_arg.resize(argCount);
			for (auto& var : a_arg) {
				ByteCode::Argument arg{};
				result &= arg.ReadFromBitStream(instructionReader, localVarBitCount, memberVarBitCount) && ConvertArgumentToVariable(arg, var);
				if (!result) {
					break;
				}
			}
		}

		return result;
	}

	// Stack-local only. No state is retained in the tasklet on handoff.
	struct CpuInterval {
		OpenPapyrus::Lifecycle::Dispatch dispatch;
		void start(VirtualMachine* vm, RE::BSScript::Stack* stack) {
			if (!OpenPapyrus::Lifecycle::Enabled(OP_CPU_SLICE)) return;
			const auto frame = stack->top;
			const auto fn = frame ? frame->owningFunction.get() : nullptr;
			dispatch.Start(OP_CPU_SLICE, vm, stack, stack->stackID, stack->frames, nullptr, frame,
				fn ? fn->GetObjectTypeName().c_str() : nullptr, fn ? fn->GetName().c_str() : nullptr);
		}
		void stop() { dispatch.Finish(OP_OK); }
	};

	void CodeTasklet::Process()
	{
		OpenPapyrus::Control::Execution executionScope;
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk15);

		// DIVERGENCE: A stack handed off in the middle of a slice (a queued return or call, a suspension, a re-queued tasklet) can be completed, resumed and freed by another tasklet
		// Holding both to prevent UAF just in case
		const auto heldStack = BSTSmartPointer(stack);
		const auto heldTasklet = BSTSmartPointer(this);

		// DIVERGENCE: Pin the subscriber set across this slice. Do not inspect frames on exit.
		OpenPapyrus::Lifecycle::Dispatch slice;
		if (OpenPapyrus::Lifecycle::Enabled(OP_PROCESS)) {
			const auto frame = stack->top;
			const auto self = frame && frame->self.IsObject() ? frame->self.GetObject() : nullptr;
			slice.Start(OP_PROCESS, vm, stack, stack->stackID, stack->frames, self.get(), frame);
		}

		CpuInterval cpu;
		cpu.start(vm, stack);
		BSBitReader instructionReader{nullptr, 0};

		SetupFromStack(instructionReader);

		if (resumeReason == ResumeReason::kFunctionReturn) {
			CompleteFunctionCall(instructionReader);
			resumeReason = ResumeReason::kNotResuming;
		} else if (resumeReason == ResumeReason::kInitialStart || resumeReason == ResumeReason::kFunctionCall
		           || resumeReason == ResumeReason::kRetryInstruction
		           || resumeReason == ResumeReason::kNotResumingNoIncrement) {
			this->resumeReason = ResumeReason::kNotResuming;
		}

		bool     keepProcessing{ true };
		uint32_t instructionsProcessed{ 0 };

		while (keepProcessing) {
			const uint32_t instructionBitPosition = instructionReader.getBitPosition(instructionDataStart);

			if (this->stack->freezeState == Stack::FreezeState::kFreezing) {
				this->topFrame->instructionPointer = instructionBitPosition;
				cpu.stop();
				vm->FreezeStack(BSTSmartPointer(stack));
				break;
			}

			if (instructionBitPosition >= this->instructionDataBitCount) {
				keepProcessing = ReturnValueAndResumeCaller(Variable(), instructionReader, cpu);
			} else {
				// switch 36 cases
				switch (const auto opCode = static_cast<OpCode>(instructionReader.readRawBits(6))) // switch jump
				{
				case OpCode::kNOP:
				{
					break;
				}
				case OpCode::kIADD:
				{
					HandleIADD(instructionReader);
					break;
				}
				case OpCode::kFADD:
				{
					HandleFADD(instructionReader);
					break;
				}
				case OpCode::kISUB:
				{
					HandleISUB(instructionReader);
					break;
				}
				case OpCode::kFSUB:
				{
					HandleFSUB(instructionReader);
					break;
				}
				case OpCode::kIMUL:
				{
					HandleIMUL(instructionReader);
					break;
				}
				case OpCode::kFMUL:
				{
					HandleFMUL(instructionReader);
					break;
				}
				case OpCode::kIDIV:
				{
					HandleIDIV(instructionReader);
					break;
				}
				case OpCode::kFDIV:
				{
					HandleFDIV(instructionReader);
					break;
				}
				case OpCode::kIMOD:
				{
					HandleIMOD(instructionReader);
					break;
				}
				case OpCode::kNOT:
				{
					HandleNOT(instructionReader);
					break;
				}
				case OpCode::kINEG:
				{
					HandleINEG(instructionReader);
					break;
				}
				case OpCode::kFNEG:
				{
					HandleFNEG(instructionReader);
					break;
				}
				case OpCode::kASSIGN:
				{
					HandleASSIGN(instructionReader);
					break;
				}
				case OpCode::kCAST:
				{
					HandleCAST(instructionReader);
					break;
				}
				case OpCode::kCMP_EQ:
				{
					HandleCMP_EQ(instructionReader);
					break;
				}
				case OpCode::kCMP_LT:
				{
					HandleCMP_LT(instructionReader);
					break;
				}
				case OpCode::kCMP_LTE:
				{
					HandleCMP_LTE(instructionReader);
					break;
				}
				case OpCode::kCMP_GT:
				{
					HandleCMP_GT(instructionReader);
					break;
				}
				case OpCode::kCMP_GTE:
				{
					HandleCMP_GTE(instructionReader);
					break;
				}
				case OpCode::kJMP:
				{
					HandleJMP(instructionReader);
					break;
				}
				case OpCode::kJMPT:
				{
					HandleJMPIfTrue(instructionReader);
					break;
				}
				case OpCode::kJMPF:
				{
					HandleJMPIfFalse(instructionReader);
					break;
				}
				case OpCode::kCALLMETHOD:
				case OpCode::kCALLPARENT:
				case OpCode::kCALLSTATIC:
				case OpCode::kPROPGET:
				case OpCode::kPROPSET:
				{
					keepProcessing = HandleCALL(instructionReader, cpu);
					break;
				}
				case OpCode::kRETURN:
				{
					keepProcessing = HandleRETURN(instructionReader, cpu);
					break;
				}
				case OpCode::kSTRCAT:
				{
					HandleSTRCAT(instructionReader);
					break;
				}
				case OpCode::kARRAY_CREATE:
				{
					HandleARRAY_CREATE(instructionReader);
					break;
				}
				case OpCode::kARRAY_LENGTH:
				{
					HandleARRAY_LENGTH(instructionReader);
					break;
				}
				case OpCode::kARRAY_GETELEMENT:
				{
					HandleARRAY_GETELEMENT(instructionReader);
					break;
				}
				case OpCode::kARRAY_SETELEMENT:
				{
					HandleARRAY_SETELEMENT(instructionReader);
					break;
				}
				case OpCode::kARRAY_FINDELEMENT:
				{
					HandleARRAY_FINDELEMENT(instructionReader, false);
					break;
				}
				case OpCode::kARRAY_RFINDELEMENT:
				{
					HandleARRAY_FINDELEMENT(instructionReader, true);
					break;
				}
				default:
				{
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, R"(Unimplemented opcode %u - aborting function)", opCode);
					callFailed = true;
					keepProcessing = ReturnValueAndResumeCaller(Variable(), instructionReader, cpu);
				}
				}
			}

			if (!keepProcessing) {
				break;
			}

			instructionsProcessed += 1;

			// 100 continued dispatch iterations per Process invocation,
			// not necessarily per frame. Save post-handler bit cursor and
			// requeue with kNotResumingNoIncrement; no extra
			// opcode/instruction increment on resumption.
			if (instructionsProcessed >= MAX_INSTRUCTIONS_PER_PROCESS) {
				topFrame->instructionPointer = instructionReader.getBitPosition(instructionDataStart);

				this->resumeReason = ResumeReason::kNotResumingNoIncrement;

				cpu.stop();
				vm->PushTask(this);

				keepProcessing = false;
			}
		}
	}

	bool CodeTasklet::ReturnValueAndResumeCaller(const Variable& returnValue, BSBitReader& reader, CpuInterval& cpu)
	{
		stack->returnValue = returnValue;
		cpu.stop();

		if (stack->frames > 1) {
			if (vm->AttemptFunctionReturn(BSTSmartPointer(stack), true, true)) {
				cpu.start(vm, stack);
				SetupFromStack(reader);
				CompleteFunctionCall(reader);
				return true; // KeepProcessing
			}
		} else if (stack->stackType == Stack::StackType::kNormal && stack->callback == nullptr && stack->freezeState == Stack::FreezeState::kUnfrozen) {
			// DIVERGENCE: For normal stacks with no callback and no freezing, there is nothing that requires queuing the return for the next frame
			// (no callback, no object init, and no stack at the end). Run the return here and return false, the stack is completely finished
			// This improve back-to-back stack event queuing, allowing a test case of 10000 simple events back-to-back to finish in 3.3 seconds instead of
			// 16 seconds for 1000 events
			vm->AttemptFunctionReturn(BSTSmartPointer(stack), true, true);
		} else {
			vm->QueueReturn(BSTSmartPointer(stack));
		}

		return false;
	}

	void CodeTasklet::CompleteFunctionCall(BSBitReader& reader)
	{
		// DIVERGENCE: Observe the caller before decoding and report the real store result.
		OpenPapyrus::Control::Decision completion;
		OP_CompletionSite detail{};
		auto& site = detail.site;
		const bool failed = callFailed;
		callFailed = false;
		const auto callIP = reader.getBitPosition(instructionDataStart);
		const bool readable = callIP < instructionDataBitCount && instructionDataBitCount - callIP >= 6;
		const auto opCode = static_cast<OpCode>(readable ? reader.readRawBits(6) : 63u);
		if (OpenPapyrus::Control::Enabled(OP_COMPLETE_CALL) && topFrame && stack->top == topFrame) {
			site.point = OP_COMPLETE_CALL;
			site.vm = vm;
			site.stack = stack;
			site.ticket.stack_id = stack->stackID;
			site.depth = stack->frames;
			site.frame = topFrame;
			site.function = topFrame->owningFunction.get();
			site.type = topFrame->owningObjectType.get();
			site.name = topFrame->owningFunction ? topFrame->owningFunction->GetName().c_str() : nullptr;
			site.self = topFrame->self.IsObject() ? topFrame->self.GetObject().get() : nullptr;
			site.ip = callIP;
			site.opcode = static_cast<uint32_t>(opCode);
			site.value = &stack->returnValue;
			completion.Select(site);
		}
		if (!readable) {
			completion.Settle(OP_ABORTED, OP_BAD_CALL);
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Instruction pointer went beyond the end of the function after returning from a function call.");
			return;
		}
		int32_t write = OP_BAD_CALL;
		uint64_t trailingArgsToSkip = 0;

		ByteCode::Argument destArg{};
		Variable           stackReturnValue{};

		switch (opCode) {
		case OpCode::kCALLMETHOD:
		case OpCode::kCALLPARENT:
		case OpCode::kCALLSTATIC:
		{
			trailingArgsToSkip = reader.readRawBits(9); // the call's own argument count

			// Function-name argument - every call variant has one.
			ByteCode::Argument::SkipFromBitStream(reader, localVarBitCount, memberVarBitCount);

			// METHOD and STATIC additionally encode an explicit call target
			// (object / class); PARENT implicitly targets self's parent class,
			// so it has nothing extra here.
			if (opCode == OpCode::kCALLMETHOD || opCode == OpCode::kCALLSTATIC)
				ByteCode::Argument::SkipFromBitStream(reader, localVarBitCount, memberVarBitCount);

			const bool decoded = destArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

			stackReturnValue = stack->returnValue;
			bool voidSlot = false;
			const bool stored = StoreVariable(destArg, stackReturnValue, false, false, 0, &voidSlot);
			write = !decoded ? OP_BAD_CALL : stored ? (voidSlot ? OP_VOID_SLOT : OP_ASSIGNED) :
				destArg.GetType() == ByteCode::Argument::Type::kNone ? OP_NO_DESTINATION : OP_WRITE_FAILED;
			break;
		}

		case OpCode::kPROPGET:
		{
			// Two fixed slots always precede the destination for property
			// access: the owning object, and the property identifier.
			ByteCode::Argument::SkipFromBitStream(reader, localVarBitCount, memberVarBitCount);
			ByteCode::Argument::SkipFromBitStream(reader, localVarBitCount, memberVarBitCount);

			const bool decoded = destArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
			stackReturnValue = stack->returnValue;
			bool voidSlot = false;
			const bool stored = StoreVariable(destArg, stackReturnValue, false, false, 0, &voidSlot);
			write = !decoded ? OP_BAD_CALL : stored ? (voidSlot ? OP_VOID_SLOT : OP_ASSIGNED) :
				destArg.GetType() == ByteCode::Argument::Type::kNone ? OP_NO_DESTINATION : OP_WRITE_FAILED;
			break;
		}

		case OpCode::kPROPSET: // inferred name - the other opcode in {0x1c, 0x1d}
		{
			// Same two fixed slots as PROPGET, but a setter has no return value
			// to store - just skip the one remaining trailing slot and move on.
			ByteCode::Argument::SkipFromBitStream(reader, localVarBitCount, memberVarBitCount);
			ByteCode::Argument::SkipFromBitStream(reader, localVarBitCount, memberVarBitCount);
			write = OP_NO_DESTINATION;
			trailingArgsToSkip = 1;
			break;
		}

		default:
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError,
				"Instruction pointer is invalid after returning from a function call.");

			stackReturnValue = stack->returnValue;
			StoreVariable(destArg, stackReturnValue, false, false, 0);
			break;
		}

		// The call's actual argument list (or, for kPROPSET, the one leftover slot).
		for (uint64_t i = 0; i < trailingArgsToSkip; i++)
			ByteCode::Argument::SkipFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (!site.frame) {
			return;
		}
		const auto matches = [&] {
			return stack->top == site.frame && topFrame == site.frame && stack->frames == site.depth &&
				stack->stackID == site.ticket.stack_id && topFrame->owningFunction.get() == site.function &&
				topFrame->instructionPointer == site.ip && site.ticket.generation == OpenPapyrus::Lifecycle::Generation();
		};
		if (!matches()) {
			completion.Settle(OP_ABORTED, write);
			return;
		}
		// DIVERGENCE: Validate the selected target before settling so the handler can choose deterministically.
		detail.next_ip = reader.getBitPosition(instructionDataStart);
		const auto target = completion.choice.target_ip;
		if (site.function && detail.next_ip <= instructionDataBitCount) {
			const auto isVoid = topFrame->owningFunction->GetReturnType().GetRawType() == TypeInfo::RawType::kNone;
			const bool fromCall = opCode == OpCode::kCALLMETHOD || opCode == OpCode::kCALLPARENT || opCode == OpCode::kCALLSTATIC;
			const bool forward = !failed && target > detail.next_ip &&
				OpenPapyrus::Control::Forward<OpCode>(reader, detail.next_ip, instructionDataBitCount, target,
					completion.choice.target_opcode, localVarBitCount, memberVarBitCount, jumpBitCount, fromCall);
			detail.resume_flags = OpenPapyrus::Control::ResumeFlags(opCode, write, failed, isVoid, forward);
		}
		const auto allowed = detail.resume_flags;
		const auto resume = completion.Settle(OP_COMMIT, write, &site);
		if (resume == OP_CONTINUE || !matches()) {
			return;
		}
		if ((resume == OP_EXIT && (allowed & OP_CAN_EXIT)) ||
			(resume == OP_EXIT_VOID && (allowed & OP_CAN_EXIT_VOID))) {
			// Fall through normal end-of-script handling. The caller stores None using its declared slot type.
			reader.seek(instructionDataStart, instructionDataBitCount);
		} else if (resume == OP_FORWARD && (allowed & OP_CAN_FORWARD)) {
			reader.seek(instructionDataStart, target);
		}
	}

	void CodeTasklet::HandleIADD(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsInt() || !leftVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do integer addition on non-integers");
			} else {
				const int32_t leftValue = leftVar.GetSInt();
				const int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue + rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleFADD(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsFloat() || !leftVar.IsFloat()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do float addition on non-floats");
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue + rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleISUB(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsInt() || !leftVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do integer subtraction on non-integers");
			} else {
				const int32_t leftValue = leftVar.GetSInt();
				const int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue - rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleFSUB(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsFloat() || !leftVar.IsFloat()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do float subtraction on non-floats");
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue - rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleIMUL(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsInt() || !leftVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do integer multiplication on non-integers");
			} else {
				const int32_t leftValue = leftVar.GetSInt();
				const int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue * rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleFMUL(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsFloat() || !leftVar.IsFloat()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do float multiplication on non-floats");
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue * rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleIDIV(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsInt() || !leftVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do integer division on non-integers");
			} else if (rightVar.GetSInt() == 0) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot divide by zero");
			} else {
				const std::int32_t leftValue = leftVar.GetSInt();
				const std::int32_t rightValue = rightVar.GetSInt();

				// DIVERGENCE: INT_MIN / -1 crashes Skyrim, wrap around instead
				destinationVar.SetSInt(rightValue == -1 ? static_cast<std::int32_t>(0u - static_cast<std::uint32_t>(leftValue)) : leftValue / rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleFDIV(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsFloat() || !leftVar.IsFloat()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do float division on non-floats");
			} else if (!(std::fabs(rightVar.GetFloat()) >= FLOAT_MINIMUM)) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot divide by zero");
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue / rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleIMOD(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsInt() || !leftVar.IsInt()) {
				// Weird message, but this is what Skyrim says
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do integer division on non-integers");
			} else if (rightVar.GetSInt() == 0) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot divide by zero");
			} else {
				const std::int32_t leftValue = leftVar.GetSInt();
				const std::int32_t rightValue = rightVar.GetSInt();

				// DIVERGENCE: INT_MIN % -1 crashes Skyrim, the remainder is always 0
				destinationVar.SetSInt(rightValue == -1 ? 0 : leftValue % rightValue);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleNOT(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto sourceArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto sourceVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= sourceArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(sourceArg, sourceVar)) {
			const bool isTruthy = sourceVar.IsTruthyValue();

			destinationVar.SetBool(!isTruthy);

			StoreVariable(destinationArg, destinationVar, false, false, 0);
		}
	}

	void CodeTasklet::HandleINEG(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto sourceArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto var = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= sourceArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(sourceArg, var)) {
			if (!var.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do integer negation on non-integer");
			} else {
				const int32_t value = var.GetSInt();
				destinationVar.SetSInt(value * -1);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleFNEG(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto arg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto var = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= arg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(arg, var)) {
			if (!var.IsFloat()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot do float negation on non-float");
			} else {
				const auto value = var.GetFloat();
				destinationVar.SetFloat(value * -1.0F);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleASSIGN(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto sourceArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto sourceVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= sourceArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup) {
			const bool variableSetup = ConvertArgumentToVariable(sourceArg, sourceVar);

			bool allowTypeMismatchAsWarning;
			if (variableSetup) {
				allowTypeMismatchAsWarning = true;
				destinationVar = sourceVar;
			} else {
				allowTypeMismatchAsWarning = false;
				destinationVar.SetNone();
			}

			StoreVariable(destinationArg, destinationVar, allowTypeMismatchAsWarning, false, 0);
		}
	}

	void CodeTasklet::HandleCAST(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto sourceArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto sourceVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= sourceArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup) {
			const bool variableSetup = ConvertArgumentToVariable(sourceArg, sourceVar);

			if (variableSetup) {
				CastAndStoreVariable(destinationArg, sourceVar);
			} else {
				destinationVar.SetNone();
				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleCMP_EQ(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(leftArg, leftVar) && ConvertArgumentToVariable(rightArg, rightVar)) {
			if (leftVar.GetType() == rightVar.GetType()) {
				const bool isEqual = !CompareVariables(leftVar, rightVar);
				destinationVar.SetBool(isEqual);
				StoreVariable(destinationArg, destinationVar, false, false, 0);
			} else if (leftVar.IsNoneObject() || rightVar.IsNoneObject()) {
				destinationVar.SetBool(VariableHasNoObjectPtr(leftVar) && VariableHasNoObjectPtr(rightVar));
				StoreVariable(destinationArg, destinationVar, false, false, 0);
			} else {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot compare non-identical types");
			}
		}
	}

	void CodeTasklet::HandleCMP_LT(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (leftVar.GetType() == rightVar.GetType()) {
				if (leftVar.IsArray()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Arrays cannot be less than another");
				} else if (leftVar.IsBool()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Boolean values cannot be less than another");
				} else if (leftVar.IsObject()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Object values cannot be less than another");
				} else {
					const bool isLess = CompareVariables(leftVar, rightVar) < 0;
					destinationVar.SetBool(isLess);
					StoreVariable(destinationArg, destinationVar, false, false, 0);
				}
			} else if (leftVar.IsNoneObject() || rightVar.IsNoneObject()) {
				// In the case of only one var being null, it is always false
				destinationVar.SetBool(false);
				StoreVariable(destinationArg, destinationVar, false, false, 0);
			} else {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot compare non-identical types");
			}
		}
	}

	void CodeTasklet::HandleCMP_LTE(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (leftVar.GetType() == rightVar.GetType()) {
				if (leftVar.IsArray()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Arrays cannot be less than another");
				} else if (leftVar.IsBool()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Boolean values cannot be less than another");
				} else if (leftVar.IsObject()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Object values cannot be less than another");
				} else {
					const bool isLess = CompareVariables(leftVar, rightVar) <= 0;
					destinationVar.SetBool(isLess);
					StoreVariable(destinationArg, destinationVar, false, false, 0);
				}
			} else if (leftVar.IsNoneObject() || rightVar.IsNoneObject()) {
				// In the case of only one var being null, it is always false
				destinationVar.SetBool(false);
				StoreVariable(destinationArg, destinationVar, false, false, 0);
			} else {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot compare non-identical types");
			}
		}
	}

	void CodeTasklet::HandleCMP_GT(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (leftVar.GetType() == rightVar.GetType()) {
				if (leftVar.IsArray()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Arrays cannot be greater than another");
				} else if (leftVar.IsBool()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Boolean values cannot be greater than another");
				} else if (leftVar.IsObject()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Object values cannot be greater than another");
				} else {
					const bool isLess = CompareVariables(leftVar, rightVar) > 0;
					destinationVar.SetBool(isLess);
					StoreVariable(destinationArg, destinationVar, false, false, 0);
				}
			} else if (leftVar.IsNoneObject() || rightVar.IsNoneObject()) {
				// In the case of only one var being null, it is always false
				destinationVar.SetBool(false);
				StoreVariable(destinationArg, destinationVar, false, false, 0);
			} else {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot compare non-identical types");
			}
		}
	}

	void CodeTasklet::HandleCMP_GTE(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (leftVar.GetType() == rightVar.GetType()) {
				if (leftVar.IsArray()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Arrays cannot be greater than another");
				} else if (leftVar.IsBool()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Boolean values cannot be greater than another");
				} else if (leftVar.IsObject()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Object values cannot be greater than another");
				} else {
					const bool isLess = CompareVariables(leftVar, rightVar) >= 0;
					destinationVar.SetBool(isLess);
					StoreVariable(destinationArg, destinationVar, false, false, 0);
				}
			} else if (leftVar.IsNoneObject() || rightVar.IsNoneObject()) {
				// In the case of only one var being null, it is always false
				destinationVar.SetBool(false);
				StoreVariable(destinationArg, destinationVar, false, false, 0);
			} else {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot compare non-identical types");
			}
		}
	}

	void CodeTasklet::HandleJMP(BSBitReader& reader) const
	{
		const auto relativeJumpValue = static_cast<std::uint32_t>(reader.readRawBits(jumpBitCount));
		reader.seek(instructionDataStart, relativeJumpValue);
	}

	void CodeTasklet::HandleJMPIfTrue(BSBitReader& reader) const
	{
		auto       arg = ByteCode::Argument();
		auto       value = Variable();
		const bool resolved = arg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		const auto jumpAmount = static_cast<std::uint32_t>(reader.readRawBits(jumpBitCount));

		if (resolved && ConvertArgumentToVariable(arg, value)) {
			if (value.IsTruthyValue()) {
				reader.seek(instructionDataStart, jumpAmount);
			}
		}
	}

	void CodeTasklet::HandleJMPIfFalse(BSBitReader& reader) const
	{
		auto       arg = ByteCode::Argument();
		auto       value = Variable();
		const bool resolved = arg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		const auto jumpAmount = static_cast<std::uint32_t>(reader.readRawBits(jumpBitCount));

		if (resolved && ConvertArgumentToVariable(arg, value)) {
			if (!value.IsTruthyValue()) {
				reader.seek(instructionDataStart, jumpAmount);
			}
		}
	}

	bool CodeTasklet::HandleCALL(BSBitReader& reader, CpuInterval& cpu)
	{
		const auto callStartPosition = reader.getBitPosition(instructionDataStart) - 6;

		topFrame->instructionPointer = callStartPosition;
		callFailed = false;

		BSTSmartPointer<IFuncCallQuery> a_query = BSTSmartPointer(this);
		BSTSmartPointer<Stack>          stackPtr = BSTSmartPointer(stack); // TODO: Should stack be BSTSmartPointer over raw ptr?

		cpu.stop();
		switch (vm->AttemptFunctionCall(stackPtr, a_query, true)) {
		case VirtualMachine::FunctionCallStatus::kRunning:
		{
			cpu.start(vm, stack);
			SetupFromStack(reader);
			return true;
		}
		case VirtualMachine::FunctionCallStatus::kComplete:
		{
			cpu.start(vm, stack);
			reader.seek(instructionDataStart, callStartPosition);
			CompleteFunctionCall(reader);
			return true;
		}
		case VirtualMachine::FunctionCallStatus::kStalled:
		{
			return false;
		}
		default:
		{
			stl::report_and_fail("Error: Unexpected function call case!");
		}
		}
	}

	bool CodeTasklet::HandleRETURN(BSBitReader& reader, CpuInterval& cpu)
	{
		ByteCode::Argument destinationArg{};
		Variable           returnValue{};
		returnValue.SetNone();

		bool resolved = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (!resolved || !ConvertArgumentToVariable(destinationArg, returnValue)) {
			callFailed = true;
			returnValue.SetNone();
		}

		bool keepProcessing = ReturnValueAndResumeCaller(returnValue, reader, cpu);

		return keepProcessing;
	}

	void CodeTasklet::HandleSTRCAT(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto leftArg = ByteCode::Argument();
		auto rightArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto leftVar = Variable();
		auto rightVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= leftArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= rightArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(rightArg, rightVar) && ConvertArgumentToVariable(leftArg, leftVar)) {
			if (!rightVar.IsString() || !leftVar.IsString()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot concatenate non-strings");
			} else {
				const auto leftString = leftVar.GetString();
				const auto rightString = rightVar.GetString();

				std::string combined;
				combined.reserve(leftString.size() + rightString.size());
				combined.append(leftString);
				combined.append(rightString);
				destinationVar.SetString(combined);

				StoreVariable(destinationArg, destinationVar, false, false, 0);
			}
		}
	}

	void CodeTasklet::HandleARRAY_CREATE(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto sourceArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto sourceVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= sourceArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(sourceArg, sourceVar)) {
			if (!sourceVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array size must be an integer");
				return;
			}

			const auto size = sourceVar.GetSInt();

			if (size < 0) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array size must be greater than 0");
				return;
			}

			// DIVERGENCE: Cap for dynamic arrays is raised to 65,536
			// This cap is arbitrary, and can be easily raised or lower as-needed. A large array means more
			// time to create, destroy and search, so it must stay somewhat reasonable
			// With the tasklet decoupling divergence, long search time will not impact frametime
			static constexpr auto MAX_ARRAY_SIZE = 0x10000; // 65536
			if (size > MAX_ARRAY_SIZE) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array size of %d is too large, must be %u or smaller", size, MAX_ARRAY_SIZE);
				return;
			}

			Variable* destinationVarPtr = nullptr;
			bool      isSelf = false;
			bool      isState = false;
			bool      resolved = GetVarForArgument(destinationArg, isSelf, isState, destinationVarPtr);

			if (resolved) {
				if (destinationVarPtr == nullptr) {
					StoreVariable(destinationArg, destinationVar, false, false, 0);
				} else {
					if (destinationVarPtr->IsArray()) {
						BSTSmartPointer<Array> newArray = nullptr;
						bool                   arrayCreated = vm->CreateArray1(destinationVarPtr->GetType(), size, newArray);

						if (arrayCreated && newArray != nullptr) {
							destinationVar.SetArray(newArray);
						}

						StoreVariable(destinationArg, destinationVar, false, false, 0);
					} else {
						FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot create an array into a non-array variable");
					}
				}
			}
		}
	}

	void CodeTasklet::HandleARRAY_LENGTH(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto sourceArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto sourceVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= sourceArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(sourceArg, sourceVar)) {
			if (!sourceVar.IsArray()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot get the length of a non-array variable");
				return;
			}

			const auto array = sourceVar.GetArray();

			uint32_t size = 0;

			if (array != nullptr) {
				size = array->size();
			}

			destinationVar.SetUInt(size);
			StoreVariable(destinationArg, destinationVar, false, false, 0);
		}
	}

	void CodeTasklet::HandleARRAY_GETELEMENT(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto arrayArg = ByteCode::Argument();
		auto indexArg = ByteCode::Argument();

		auto indexVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= arrayArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= indexArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(indexArg, indexVar)) {
			if (!indexVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array element index must be an integer");
				return;
			}

			const int32_t arrayIndex = indexVar.GetSInt();

			bool      isSelf = false;
			bool      isState = false;
			Variable* outArray = nullptr;

			bool resolved = GetVarForArgument(arrayArg, isSelf, isState, outArray);

			if (!resolved || outArray == nullptr || !outArray->IsArray()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Variable isn't an array and cannot be indexed");
				return;
			}

			Variable* outArrayElement = nullptr;
			resolved = GetVarFromArray(*outArray, arrayIndex, outArrayElement);

			if (resolved && outArrayElement != nullptr) {
				BSSpinLockGuard guard(outArray->GetArray()->getLock());
				CastAndStoreVariable(destinationArg, *outArrayElement);
			}
		}
	}

	void CodeTasklet::HandleARRAY_SETELEMENT(BSBitReader& reader) const
	{
		auto destinationArg = ByteCode::Argument();
		auto indexArg = ByteCode::Argument();
		auto newElementArg = ByteCode::Argument();

		auto indexVar = Variable();
		auto newElementVar = Variable();

		bool argsSetup = destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= indexArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= newElementArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(indexArg, indexVar) && ConvertArgumentToVariable(newElementArg, newElementVar)) {
			if (!indexVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array element index must be an integer");
				return;
			}

			const auto arrayIndex = indexVar.GetSInt();
			StoreVariable(destinationArg, newElementVar, false, true, arrayIndex);
		}
	}

	void CodeTasklet::HandleARRAY_FINDELEMENT(BSBitReader& reader, bool reverseFind) const
	{
		// TODO: Correct these names to match what they really are
		auto arrayArg = ByteCode::Argument();
		auto destinationArg = ByteCode::Argument();
		auto itemToSearchArg = ByteCode::Argument();
		auto startIndexArg = ByteCode::Argument();

		auto destinationVar = Variable();
		auto itemToSearchVar = Variable();
		auto startIndexVar = Variable();

		bool argsSetup = arrayArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= destinationArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= itemToSearchArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);
		argsSetup &= startIndexArg.ReadFromBitStream(reader, localVarBitCount, memberVarBitCount);

		if (argsSetup && ConvertArgumentToVariable(itemToSearchArg, itemToSearchVar) && ConvertArgumentToVariable(startIndexArg, startIndexVar)) {
			if (!startIndexVar.IsInt()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array start index must be an integer");
				return;
			}

			bool      isSelf = false;
			bool      isState = false;
			Variable* outVariablePtr = nullptr;

			bool resolved = GetVarForArgument(arrayArg, isSelf, isState, outVariablePtr);

			if (!resolved) {
				return;
			}

			if (outVariablePtr == nullptr || !outVariablePtr->IsArray()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Variable isn't an array and cannot be searched");
				return;
			}

			if (!itemToSearchVar.IsNoneObject() && itemToSearchVar.GetType() != outVariablePtr->GetType().GetElementTypeOfArray()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Type of element to find doesn't match array element type");
				return;
			}

			auto array = outVariablePtr->GetArray();
			std::int32_t foundIndex = -1;
			if (array != nullptr) {
				auto startIndex = startIndexVar.GetSInt();

				if (reverseFind && startIndex == -1) {
					startIndex = array->size() - 1;
				}


				if (startIndex < 0 || startIndex >= (int32_t)array->size()) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array start index %d is out of range (%d-%u)", startIndex, reverseFind ? -1 : 0, array->size() - 1);
				} else {
					BSSpinLockGuard guard(array->getLock());

					// Find first element that matches `secondVar`, including none if secondVar is none
					for (int i = startIndex; i < (int32_t)array->size() && i >= 0; reverseFind ? i-- : i++) {
						const auto& arrayElement = array->operator[](i);
						auto arrayElementIsNoneObject = arrayElement.IsNoneObject() || (arrayElement.IsObject() && arrayElement.GetObject() == nullptr);
						if (itemToSearchVar.IsNoneObject() && arrayElementIsNoneObject) {
							foundIndex = i;
							break;
						}

						if (!itemToSearchVar.IsNoneObject() && CompareVariables(arrayElement, itemToSearchVar) == 0) {
							foundIndex = i;
							break;
						}
					}
				}
			}

			destinationVar.SetSInt(foundIndex);

			StoreVariable(destinationArg, destinationVar, false, false, 0);
		}
	}

	// DIVERGENCE: Report actual assignment to the call completion observer.
	bool CodeTasklet::StoreVariable(const ByteCode::Argument& a_argIdentifier, const Variable& a_variable, const bool allowTypeMismatchAsWarning, const bool isArrayIndexed, const std::int32_t arrayIndex, bool* voidSlot) const
	{
		bool      isSelf = false;
		bool      isState = false;
		Variable* destVariable{ nullptr };

		// Acquire ptr to the real object variable. The variable MUST NOT BE COPIED, it has to modified at the source!
		bool                   resolved = GetVarForArgument(a_argIdentifier, isSelf, isState, destVariable);
		BSTSmartPointer<Array> heldArrayObject = nullptr;

		if (resolved && isArrayIndexed) {
			if (destVariable != nullptr) {
				const auto tempVariable = destVariable;
				bool       indexed = GetVarFromArray(*tempVariable, arrayIndex, destVariable);

				if (!indexed || destVariable == nullptr) {
					resolved = false;
				} else {
					// DIVERGENCE: Vanilla holds (and later locks) the indexed element if that element is itself an array. Papyrus generally doesn't accept
					// an array of arrays, so nothing is every actually locked. The array containing the destination write is now correctly held, fixing
					// this bug. It is unknown how this bug would've manifest, most likely as a very rare torn-write/read of a variable in an array
					heldArrayObject = tempVariable->GetArray();
				}
			} else {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Variable isn't an array and cannot be indexed");
				resolved = false;
			}
		}

		if (isSelf) {
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Self variable is read-only, cannot assign a value to it");
			return false;
		}

		if (isState && topFrame->self.IsObject() && topFrame->self.GetObject() != nullptr) {
			const auto object = topFrame->self.GetObject();

			if (!a_variable.IsString()) {
				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot set an object to a non-string state");
			} else {
				// TODO: Weird bug where we receive `nullptr` or otherwise invalid empty states. Using explicit "" string as workaround
				// Skyrim uses the empty string this way, but this should be a compiler artifact, not an explicit C++ statement here
				if (a_variable.GetString().empty()) {
					object->currentState = BSFixedString("");
				} else {
					object->currentState = a_variable.GetString();
				}
				return true;
			}
		}

		// --- Main assignment: type-check, then actually write the value ---
		if (resolved && destVariable != nullptr) {
			if (voidSlot) {
				*voidSlot = destVariable->GetType().GetRawType() == TypeInfo::RawType::kNone;
			}
			bool resetOnMismatch = false;

			if (a_variable.GetType() != destVariable->GetType()) {
				BSFixedString destVarName;

				// Resolving the destination's human-readable name is skipped only in
				// the one safe case: source is None and destination can legally hold
				// None (object or array type, or IsNoneCompatible(destVarPtr)).
				bool needsNameForMismatch = true;
				if (a_variable.IsNoneObject()) {
					needsNameForMismatch = !destVariable->IsArray() && !destVariable->IsObject();
				}

				if (needsNameForMismatch) {
					switch (a_argIdentifier.GetType()) {
					case ByteCode::Argument::Type::kLocalVarIdx:
					{
						uint32_t localVarIdx = a_argIdentifier.GetLocalVarIdx();
						this->topFrame->owningFunction->GetVarNameForStackIndex(localVarIdx, destVarName);
						break;
					}
					case ByteCode::Argument::Type::kMemberVarIdx:
					{
						const uint32_t memberVarIdx = a_argIdentifier.GetMemberVarIdx();
						if (memberVarIdx == MEMBER_SELF_INDEX)
							destVarName = MEMBER_SELF;
						else if (memberVarIdx == MEMBER_STATE_INDEX)
							destVarName = MEMBER_STATE;
						else if (this->topFrame->self.IsObject() && this->topFrame->self.GetObject() != nullptr) {
							ObjectTypeInfo::VariableInfo info;
							this->topFrame->self.GetObject()->type->LookupMemberVariable(info, memberVarIdx - 2);
							destVarName = info.name;
						}
						break;
					}
					default:
					{
						break;
					}
					}
				}

				if (!a_variable.IsNoneObject()) {
					if (allowTypeMismatchAsWarning) {
						FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kWarning, R"(Mismatched types assigning to variable named "%s" - assigning None)", destVarName.c_str());
						resetOnMismatch = true;
					} else {
						FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, R"(Mismatched types assigning to variable named "%s")", destVarName.c_str());
						resolved = false;
					}
				} else {
					if (!destVariable->IsArray() && !destVariable->IsObject()) {
						FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kWarning, R"(Assigning None to a non-object variable named "%s")", destVarName.c_str());
					}
				}
			}

			if (resolved) {
				std::optional<BSSpinLockGuard> arrayGuard;
				if (heldArrayObject != nullptr) {
					arrayGuard.emplace(heldArrayObject->getLock());
				}

				const bool sourceHasNoObject = VariableHasNoObjectPtr(a_variable);

				if (resetOnMismatch || sourceHasNoObject) {
					// Reset value, keep type
					*destVariable = Variable(destVariable->GetType());
				} else {
					*destVariable = a_variable;
				}
				return !resetOnMismatch;
			}
		}
		return false;
	}

	void CodeTasklet::CastAndStoreVariable(const ByteCode::Argument& a_argIdentifier, const Variable& a_variable) const
	{
		bool      isSelf = false;
		bool      isState = false;
		Variable* destVariable{ nullptr };

		// Acquire ptr to the real object variable. The variable MUST NOT BE COPIED, it has to modified at the source!
		const bool resolved = GetVarForArgument(a_argIdentifier, isSelf, isState, destVariable);

		if (isSelf) {
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Self variable is read-only, cannot assign a value to it");
			return;
		}

		Variable outVariable{};
		if (isState && topFrame->self.IsObject() && topFrame->self.GetObject() != nullptr) {
			const auto object = topFrame->self.GetObject();

			auto emptyStringVar = Variable();
			emptyStringVar.SetString("");
			ConvertVariable(outVariable, emptyStringVar, a_variable);

			if (outVariable.IsString()) {
				object->currentState = outVariable.GetString();
			}
		}

		if (resolved && destVariable != nullptr) {
			ConvertVariable(outVariable, *destVariable, a_variable);

			*destVariable = outVariable;
		}
	}

	Variable& CodeTasklet::ConvertVariable(Variable& a_result, const Variable& varWithTargetType, const Variable& sourceVar) const
	{
		a_result.SetNone();
		auto targetType = varWithTargetType.GetType();
		if (sourceVar.GetType() == targetType) {
			a_result = sourceVar;
			return a_result;
		}

		const auto sourceType = sourceVar.GetType().GetUnmangledRawType();

		switch (targetType.GetUnmangledRawType()) {
		case TypeInfo::RawType::kNone:
		{
			// Note: Skyrim technically just returns when NONE type. For safety/readability we explicitly set to None
			// TODO: Validate this is correct
			a_result.SetNone();
			return a_result;
		}
		case TypeInfo::RawType::kObject:
		{
			if (sourceType == TypeInfo::RawType::kNone || (sourceVar.IsObject() && sourceVar.GetObject() == nullptr)) {
				// None value, but retains target type
				a_result = Variable(targetType);
				return a_result;
			}

			if (sourceType == TypeInfo::RawType::kObject) {
				BSTSmartPointer<Object> resultPtr = nullptr;
				bool                    success = vm->CastObject(sourceVar.GetObject(), BSTSmartPointer(targetType.GetTypeInfo()), resultPtr);
				if (success && resultPtr != nullptr) {
					// Must retain target type, *not* result type (e.g. Casting `MyQuest` to `Quest` preserves `Quest` type, even though Object if `MyQuest`)
					a_result.SetObject(resultPtr, targetType.GetRawType());
					return a_result;
				}

				// None value, but retains target type
				a_result = Variable(targetType);
				return a_result;
			}
			// Any other source (string, int, float, bool, array) is an invalid cast, but the original first assigns a null of the target type, so the destination
			// keeps its type when the caller stores the result. The error is reported below
			a_result = Variable(targetType);
			break;
		}
		case TypeInfo::RawType::kString:
		{
			char stringResult[0x400];
			FormatVariableValueName(sourceVar, stringResult, sizeof(stringResult), false, false);
			a_result.SetString(stringResult);
			return a_result;
		}
		case TypeInfo::RawType::kInt:
		{
			if (sourceVar.IsString()) {
				// Note: Skyrim doesn't error check the result, so we don't either
				a_result.SetSInt(std::strtol(sourceVar.GetString().data(), nullptr, 10));
				return a_result;
			}
			if (sourceVar.IsFloat()) {
				// Static Cast truncates to whole number, like Skyrim does
				a_result.SetSInt(static_cast<int>(sourceVar.GetFloat()));
				return a_result;
			}
			if (sourceVar.IsBool()) {
				a_result.SetSInt(sourceVar.GetBool() ? 1 : 0);
				return a_result;
			}
			break;
		}
		case TypeInfo::RawType::kFloat:
		{
			if (sourceVar.IsString()) {
				// Note: Skyrim doesn't error check the result, so we don't either
				a_result.SetFloat(static_cast<float>(std::strtod(sourceVar.GetString().data(), nullptr)));
				return a_result;
			}
			if (sourceVar.IsInt()) {
				a_result.SetFloat(static_cast<float>(sourceVar.GetSInt()));
				return a_result;
			}
			if (sourceVar.IsBool()) {
				a_result.SetFloat(sourceVar.GetBool() ? 1.0f : 0.0f);
				return a_result;
			}
			break;
		}
		case TypeInfo::RawType::kBool:
		{
			a_result.SetBool(sourceVar.IsTruthyValue());
			return a_result;
		}
		case TypeInfo::RawType::kNoneArray:
		case TypeInfo::RawType::kObjectArray:
		case TypeInfo::RawType::kStringArray:
		case TypeInfo::RawType::kIntArray:
		case TypeInfo::RawType::kFloatArray:
		case TypeInfo::RawType::kBoolArray:
		{
			// Fall through to error
			break;
		}
		default:
		{
			stl::report_and_fail("Unrecognized raw type for converting");
		}
		}

		// Only reached on failure
		FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot cast from %s to %s",
			sourceVar.GetType().TypeAsString().c_str(), varWithTargetType.GetType().TypeAsString().c_str()
			);
		return a_result;
	}


	bool CodeTasklet::ConvertArgumentToVariable(const ByteCode::Argument& argument, Variable& outVariable) const
	{
		switch (argument.GetType()) {
		case ByteCode::Argument::Type::kNone:
		{
			outVariable.SetNone();
			return true;
		}
		case ByteCode::Argument::Type::kIdentifier:
		{
			const auto identifier = argument.GetString();
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Argument variable %s was not successfully looked up", identifier.c_str());
			return false;
		}
		case ByteCode::Argument::Type::kString:
		{
			outVariable.SetString(argument.GetString());
			return true;
		}
		case ByteCode::Argument::Type::kInt:
		{
			outVariable.SetSInt(argument.GetInt());
			return true;
		}
		case ByteCode::Argument::Type::kFloat:
		{
			outVariable.SetFloat(argument.GetFloat());
			return true;
		}
		case ByteCode::Argument::Type::kBool:
		{
			outVariable.SetBool(argument.GetBool());
			return true;
		}
		case ByteCode::Argument::Type::kLocalVarIdx:
		{
			const auto localVarIdx = argument.GetLocalVarIdx();
			outVariable = topFrame->GetStackFrameVariable(localVarIdx, frameMemoryPage);
			return true;
		}
		case ByteCode::Argument::Type::kMemberVarIdx:
		{
			if (const auto memberVarIdx = argument.GetMemberVarIdx(); memberVarIdx == MEMBER_SELF_INDEX) {
				outVariable = topFrame->self;
				return true;
			} else if (memberVarIdx == MEMBER_STATE_INDEX) {
				if (!topFrame->self.IsObject() || topFrame->self.GetObject() == nullptr) {
					FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Static functions cannot retrieve object state");
					return false;
				}

				outVariable.SetString(topFrame->self.GetObject()->currentState);
				return true;
			} else {
				if (!topFrame->self.IsObject() || topFrame->self.GetObject() == nullptr) {
					return false;
				}

				outVariable = topFrame->self.GetObject()->variables[memberVarIdx - 2];
				return true;
			}
		}
		default:
		{
			stl::report_and_fail("Unknown argument type for ConvertArgumentToVariable");
		}
		}
	}


	// outVariable is pointer ref to prevent copying of the variable. It *must* be the actual variable stored in the object, not a copy
	bool CodeTasklet::GetVarForArgument(const ByteCode::Argument& argument, bool& isSelf, bool& isState, Variable*& outVariable) const
	{
		isSelf = false;
		isState = false;

		switch (argument.GetType()) {
		case ByteCode::Argument::Type::kNone:
		case ByteCode::Argument::Type::kString:
		case ByteCode::Argument::Type::kInt:
		case ByteCode::Argument::Type::kFloat:
		case ByteCode::Argument::Type::kBool:
		{
			// Literal Type, cannot perform a lookup here
			return false;
		}
		case ByteCode::Argument::Type::kIdentifier:
		{
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, R"(Attempting to manipulate variable "%s" was not successfully looked up)", argument.GetString().c_str());
			return false;
		}
		case ByteCode::Argument::Type::kLocalVarIdx:
		{
			const auto localVarIdx = argument.GetLocalVarIdx();
			outVariable = &topFrame->parent->GetStackFrameVariable(topFrame, localVarIdx, frameMemoryPage);
			return true;
		}

		case ByteCode::Argument::Type::kMemberVarIdx:
		{
			switch (const auto memberVarIdx = argument.GetMemberVarIdx()) {
			case MEMBER_SELF_INDEX:
			{
				outVariable = &topFrame->self;
				isSelf = true;
				return true;
			}
			case MEMBER_STATE_INDEX:
			{
				// Appears to check if the stackframe represents a static or non-static function
				const bool isStaticFunction = !topFrame->self.IsObject() || topFrame->self.GetObject() == nullptr;

				if (!isStaticFunction) {
					outVariable = nullptr;
					isState = true;
					return true;
				}

				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Static functions cannot set state");
				return false;
			}
			default:
			{
				if (topFrame->self.IsObject() && topFrame->self.GetObject() != nullptr) {
					const auto objectRef = topFrame->self.GetObject();
					outVariable = &objectRef->variables[memberVarIdx - 2];
					return true;
				}

				FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Static functions cannot set member variables");
				return false;
			}
			}
		}
		}
		return false;
	}

	// outVariable is pointer ref to prevent copying of the variable. It *must* be the actual variable stored in the array, not a copy!
	bool CodeTasklet::GetVarFromArray(const Variable& arrayVariable, const std::int32_t arrayIndex, Variable*& outVariable) const
	{
		outVariable = nullptr;
		if (!arrayVariable.IsArray()) {
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot access an element of a non-array variable");
			return false;
		}

		const auto array = arrayVariable.GetArray();

		if (array == nullptr) {
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Cannot access an element of a None array");
			return false;
		}
		if (arrayIndex < 0 || static_cast<size_t>(arrayIndex) >= array->size()) {
			FormatAndPostError(errorLogger, stack, ErrorLogger::Severity::kError, "Array index %d is out of range (0-%u)", arrayIndex, array->size() - 1);
			return false;
		}
		outVariable = &array->operator[](arrayIndex); // TODO: Verify that this *does not copy*
		return true;
	}

	void CodeTasklet::SetupFromStack(BSBitReader& reader)
	{
		this->instructionDataStart = nullptr;
		this->jumpBitCount = 0;
		this->localVarBitCount = 0;
		this->memberVarBitCount = 0;
		this->instructionDataBitCount = 0;
		this->frameMemoryPage = 0;
		const auto top = this->stack->top;
		this->topFrame = top;

		if (!top || !top->instructionsValid)
			return;

		// TODO: Check if `owningFunction` should always be ScriptFunction. Likely not depending on other RE findings
		const auto topOwningFunction = reinterpret_cast<ScriptFunction*>(top->owningFunction.get());

		if (topOwningFunction != nullptr && topOwningFunction->instructions.instructions != nullptr) {
			void* instructionsStart = topOwningFunction->instructions.instructions;
			this->instructionDataStart = instructionsStart;

			if (instructionsStart) {
				// TODO: This narrow conversion for jumpBitCount is odd, worth validating
				this->jumpBitCount = static_cast<std::int8_t>(topOwningFunction->instructions.jumpTargetBitCount);
				this->localVarBitCount = topOwningFunction->instructions.localVariableBitCount;
				this->memberVarBitCount = topOwningFunction->instructions.memberVariableBitCount;
				this->instructionDataBitCount = topOwningFunction->instructions.numInstructionBits;

				const uint32_t instructionPointer = this->topFrame->instructionPointer;
				reader.seek(instructionDataStart, instructionPointer);
			}
		}

		this->frameMemoryPage = stack->GetPageForFrame(topFrame);
	}
}