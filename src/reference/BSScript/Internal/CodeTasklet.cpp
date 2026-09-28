#include "CodeTasklet.h"

#include "VirtualMachine.h"
#include "reference/TLSTaskFlagGuard.h"

namespace Source::BSScript::Internal
{
	constexpr auto MAX_INSTRUCTIONS_PER_PROCESS = 100;

	void CodeTasklet::Process()
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk15);

		BSBitReader instructionReader{ .word = nullptr, .bitOffset = 0 };

		SetupFromStack(instructionReader);

		if (resumeReason == ResumeReason::kFunctionReturn) {
			CALL(0x1278DB0, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
			resumeReason = ResumeReason::kNotResuming;
		} else if (resumeReason == ResumeReason::kInitialStart || resumeReason == ResumeReason::kFunctionCall
		           || resumeReason == ResumeReason::kRetryInstruction
		           || resumeReason == ResumeReason::kNotResumingNoIncrement) {
			this->resumeReason = ResumeReason::kNotResuming;
		}

		bool keepProcessing{ true };
		uint32_t instructionsProcessed{ 0 };

		while (keepProcessing) {
			const uint32_t instructionBitPosition = instructionReader.getBitPosition(instructionDataStart);

			if (this->stack->freezeState == Stack::FreezeState::kFreezing) {
				this->topFrame->instructionPointer = instructionBitPosition;
				// VirtualMachine::FreezeStack
				CALL(0x1261600, void, VirtualMachine*, RE::BSScript::Stack*)(vm, stack);
				break;
			}

			if (instructionBitPosition >= this->instructionDataBitCount) {
				keepProcessing = false;
				auto noneVariable = Variable{};
				noneVariable.SetNone();
				stack->returnValue = noneVariable;

				if (stack->frames > 1) {
					// VirtualMachine::AttemptFunctionReturn
					if (CALL(0x1262760, bool, VirtualMachine*, RE::BSScript::Stack*, bool, bool)(vm, stack, true, true)) {
						SetupFromStack(instructionReader);

						CALL(0x1278DB0, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
						keepProcessing = true;
					}
				} else {
					CALL(0x1261350, bool, VirtualMachine*, RE::BSScript::Stack*)(vm, stack);
				}
			} else {
				const auto opCode = static_cast<OpCode>(instructionReader.readRawBits(6));

				// switch 36 cases
				switch (opCode) // switch jump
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
					CALL(0x127A8F0, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kINEG:
				{
					CALL(0x127AA40, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kFNEG:
				{
					CALL(0x127AC20, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kASSIGN:
				{
					CALL(0x127AE10, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kCAST:
				{
					CALL(0x127AF30, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kCMP_EQ:
				{
					CALL(0x127B060, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kCMP_LT:
				{
					CALL(0x127B320, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kCMP_LTE:
				{
					CALL(0x127B600, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kCMP_GT:
				{
					CALL(0x127B8E0, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kCMP_GTE:
				{
					CALL(0x127BBC0, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kJMP:
				{
					CALL(0x127BEA0, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kJMPT:
				{
					CALL(0x127BF30, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kJMPF:
				{
					CALL(0x127C070, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kCALLMETHOD:
				case OpCode::kCALLPARENT:
				case OpCode::kCALLSTATIC:
				case OpCode::kPROPGET:
				case OpCode::kPROPSET:
				{
					keepProcessing = CALL(0x127C1B0, bool, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kRETURN:
				{
					keepProcessing = CALL(0x127C2A0, bool, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kSTRCAT:
				{
					CALL(0x127C360, bool, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kARRAY_CREATE:
				{
					CALL(0x127C650, bool, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kARRAY_LENGTH:
				{
					CALL(0x127CA30, bool, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kARRAY_GETELEMENT:
				{
					CALL(0x127CC50, bool, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kARRAY_SETELEMENT:
				{
					CALL(0x127CFC0, bool, CodeTasklet*, BSBitReader&)(this, instructionReader);
					break;
				}
				case OpCode::kARRAY_FINDELEMENT:
				{
					CALL(0x127D200, bool, CodeTasklet*, BSBitReader&, bool)(this, instructionReader, false);
					break;
				}
				case OpCode::kARRAY_RFINDELEMENT:
				{
					CALL(0x127D200, bool, CodeTasklet*, BSBitReader&, bool)(this, instructionReader, true);
					break;
				}
				default:
				{
					char message[0x400];
					// BufferCount
					// Buffer
					std::snprintf(message, 0x400,
						// jumptable 00000001412782B4 default case
						"Unimplemented opcode %u - aborting function", opCode);

					errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);

					// variableReference
					auto noneVariable = Variable{};
					noneVariable.SetNone();
					keepProcessing = false;
					stack->returnValue = noneVariable;

					if (stack->frames > 1) {
						// VirtualMachine::AttemptFunctionReturn
						if (CALL(0x1262760, bool, VirtualMachine*, RE::BSScript::Stack*, bool, bool)(vm, stack, true, true)) {
							SetupFromStack(instructionReader);

							CALL(0x1278DB0, void, CodeTasklet*, BSBitReader&)(this, instructionReader);
							keepProcessing = true;
						}
					} else {
						CALL(0x1261350, bool, VirtualMachine*, RE::BSScript::Stack*)(vm, stack);
					}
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

				vm->PushTask(this);

				keepProcessing = false;
			}
		}
	}

	// Instructions needs to be aligned
	static_assert(sizeof(IFunction) == 0x10);
	static_assert(sizeof(ScriptFunction) == 0x80);
	static_assert(offsetof(ScriptFunction, instructions) == 0x48);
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
		auto topOwningFunction = BSTSmartPointer(reinterpret_cast<ScriptFunction*>(top->owningFunction.get()));

        if (topOwningFunction != nullptr && topOwningFunction->instructions.instructions != nullptr)
        {

            void* instructionsStart = topOwningFunction->instructions.instructions;
            this->instructionDataStart = instructionsStart;

            if (instructionsStart)
            {
            	// TODO: This narrow conversion for jumpBitCount is odd, worth validating
                this->jumpBitCount = topOwningFunction->instructions.jumpTargetBitCount;
                this->localVarBitCount = topOwningFunction->instructions.localVariableBitCount;
                this->memberVarBitCount = topOwningFunction->instructions.memberVariableBitCount;
                this->instructionDataBitCount = topOwningFunction->instructions.numInstructionBits;

                const uint32_t instructionPointer = this->topFrame->instructionPointer;
            	const auto wordOffset = instructionPointer >> 6;
            	const auto instructionWordPointer = ((std::uintptr_t) instructionsStart) + (wordOffset * 8);

            	reader.word = reinterpret_cast<uint64_t const*>(instructionWordPointer);
            	reader.bitOffset = instructionPointer & 0x3F;
            }
        }

        this->frameMemoryPage = CALL(0x1244970, uint32_t, RE::BSScript::Stack*, RE::BSScript::StackFrame*)(stack, topFrame);
	}

	bool CodeTasklet::ConvertArgumentToVariable(ByteCode::Argument& argument, Variable& outVariable)
	{
		return CALL(0x127E630, bool, CodeTasklet*, ByteCode::Argument&, Variable&)(this, argument, outVariable);
	}

	void CodeTasklet::HandleIADD(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do integer addition on non-integers", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const int32_t leftValue = leftVar.GetSInt();
				const int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue + rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleFADD(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do float addition on non-floats", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue + rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleISUB(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do integer subtraction on non-integers", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const int32_t leftValue = leftVar.GetSInt();
				const int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue - rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleFSUB(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do float subtraction on non-floats", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue - rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleIMUL(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do integer multiplication on non-integers", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const int32_t leftValue = leftVar.GetSInt();
				const int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue * rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleFMUL(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do float multiplication on non-floats", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue * rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleIDIV(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do integer division on non-integers", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const std::int32_t leftValue = leftVar.GetSInt();
				const std::int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue / rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleFDIV(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do float division on non-floats", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const auto leftValue = leftVar.GetFloat();
				const auto rightValue = rightVar.GetFloat();

				destinationVar.SetFloat(leftValue / rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}

	void CodeTasklet::HandleIMOD(BSBitReader& reader)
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
				char message[0x60];
				// TODO: When implementing, check all other error sources to see if they need this particular formatting
				// Weird message for IMOD, but this is what SkyrimSE.exe says
				CALL(0x1240A50, void, Stack*, const char*, uint32_t, const char*, uint32_t)(stack, "Cannot do integer division on non-integers", 2, message, 0x400);
				errorLogger->PostErrorImpl(message, ErrorLogger::Severity::kError);
			} else {
				const std::int32_t leftValue = leftVar.GetSInt();
				const std::int32_t rightValue = rightVar.GetSInt();

				destinationVar.SetSInt(leftValue % rightValue);

				// SetVariable
				CALL(0x127D780, void, CodeTasklet*, ByteCode::Argument&, Variable&, bool, bool, bool)(this, destinationArg, destinationVar, false, false, false);
			}
		}
	}



}