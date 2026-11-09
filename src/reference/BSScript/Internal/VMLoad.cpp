#include "VirtualMachine.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"
#include "RawFuncCallQuery.h"

// TODO: Sort functions and continue moving statics into appropriate places

#undef GetObject

namespace Source::BSScript::Internal
{
	// sub_141287010 - reads the pending call of a function message: call type, object type, function name, self and arguments; mirror of WriteFuncCallQuery
	bool VirtualMachine::ReadFuncCallQuery(LoadStorageWrapper* a_storage, bool* a_bOk, BSTSmartPointer<IFuncCallQuery>& a_out)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using CallType = IFuncCallQuery::CallType;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		a_out = nullptr;

		std::uint8_t callType = 0;
		bool         ok = a_storage->ReadValue(callType) == ErrorCode::kSuccess && callType < 4;

		auto* strings = GetReadableStringTable();

		BSFixedString                   typeName("");
		BSTSmartPointer<ObjectTypeInfo> objectType;
		ok = ok && strings->ReadString(a_storage, typeName);
		if (!typeName.empty()) {
			// a type that cannot be resolved is not a stream failure, it only clears the caller's flag
			*a_bOk = GetScriptObjectType1(typeName, objectType) && objectType && *a_bOk;
		}

		BSFixedString functionName("");
		ok = ok && strings->ReadString(a_storage, functionName);

		Variable self;
		ok = ok && self.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bOk);

		std::uint32_t argCount = 0;
		ok = ok && a_storage->ReadValue(argCount) == ErrorCode::kSuccess; // argCount stays 0 when the read fails

		BSScrapArray<Variable> args;
		args.reserve(argCount);
		Variable arg;
		for (std::uint32_t i = 0; i < argCount && ok; ++i) {
			ok = arg.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bOk);
			args.push_back(arg); // appended even when the load failed, as in the original; the array is dropped then
		}

		if (ok) {
			a_out = BSTSmartPointer(new RawFuncCallQuery(static_cast<CallType>(callType), objectType, functionName, self, args));
		}
		return ok;
	}

	// sub_141256180 - reads one queued function message: its type, the stack it belongs to, and the pending call if it has one
	bool VirtualMachine::ReadFunctionMessage(FunctionMessage& a_message, LoadStorageWrapper* a_storage, bool* a_bOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint8_t type = 0;
		bool         ok = a_storage->ReadValue(type) == ErrorCode::kSuccess; // type stays 0 when the read fails
		a_message.type = static_cast<FunctionMessage::Type>(type);           // stored even on failure, as in the original
		ok = ok && type < 3;

		std::uint32_t stackID = 0;
		ok = ok && a_storage->ReadValue(stackID) == ErrorCode::kSuccess;

		*a_bOk = GetStackByID(stackID, a_message.stack) && *a_bOk; // runs even after failed reads, with id 0

		if (ok) {
			std::uint8_t hasQuery = 0;
			ok = a_storage->ReadValue(hasQuery) == ErrorCode::kSuccess;
			if (ok && hasQuery != 0) {
				// no clearing of funcQuery beforehand, ReadFuncCallQuery releases it itself
				const bool loaded = ReadFuncCallQuery(a_storage, a_bOk, a_message.funcQuery);
				return loaded && a_message.funcQuery != nullptr;
			}
		}

		a_message.funcQuery = nullptr;
		return ok;
	}


	// sub_141278740 - reads the tasklet's resume reason, the last byte of a stack body; mirror of WriteCodeTasklet
	static bool ReadCodeTasklet(RE::BSScript::Internal::CodeTasklet* a_tasklet, BSStorage* a_storage)
	{
		std::uint8_t reason = 0; // stays 0 when the read fails
		const bool   readOk = a_storage->ReadValue(reason) == BSStorageDefs::ErrorCode::kSuccess;
		a_tasklet->resumeReason = static_cast<RE::BSScript::Internal::CodeTasklet::ResumeReason>(reason); // stored even for an invalid byte, as in the original
		return readOk && reason < 6;
	}

	// sub_141245650 - reads a stack body: state, freeze state, return value, flags, type, next stack, callback record, frames, tasklet
	bool VirtualMachine::ReadStackBody(Stack* a_stack, LoadStorageWrapper* a_storage, bool* a_bOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto post = [&](const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, Severity::kError);
		};
		const auto stackID = static_cast<std::uint32_t>(a_stack->stackID);

		// the original shares one byte between the state, freeze state and stack type, and stores each field unconditionally;
		// ReadValue only assigns on success, so a failed read leaves the previous value, as in the original
		std::uint8_t value = 0;
		bool         ok = a_storage->ReadValue(value) == ErrorCode::kSuccess;
		a_stack->state = static_cast<Stack::State>(value);
		ok = ok && value < 9;

		if (ok) {
			ok = a_storage->ReadValue(value) == ErrorCode::kSuccess && value < 3;
		}
		a_stack->freezeState = static_cast<Stack::FreezeState>(value);

		if (ok) {
			ok = a_stack->returnValue.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bOk);
		}

		std::uint8_t flags = 0;
		if (ok) {
			ok = a_storage->ReadValue(flags) == ErrorCode::kSuccess &&
			     a_storage->ReadValue(value) == ErrorCode::kSuccess && value < 3;
		}
		a_stack->stackType = static_cast<Stack::StackType>(value);

		if ((flags & 1) == 0) {
			a_stack->nextStack = nullptr;
		} else {
			std::uint32_t nextStackID = 0;
			ok = ok && a_storage->ReadValue(nextStackID) == ErrorCode::kSuccess;
			*a_bOk = GetStackByID(nextStackID, a_stack->nextStack) && *a_bOk; // runs even after failed reads, with id 0
		}

		ok = ok && stackCallbackSaveInterface->LoadCallback(a_storage, a_bOk, a_stack->callback); // slot 2

		std::uint32_t frameCount = 0;
		bool          frameOk = ok && a_storage->ReadValue(frameCount) == ErrorCode::kSuccess; // frameCount stays 0 when the read fails

		std::uint32_t frameSize = 0; // keeps its previous value when a read fails, as in the original
		for (std::uint32_t i = 0; i < frameCount && frameOk; ++i) {
			frameOk = a_storage->ReadValue(frameSize) == ErrorCode::kSuccess;
			if (!frameOk) {
				post("Failed read frame %u size for stack %u from save game", i, stackID);
				continue;
			}

			frameOk = a_stack->PushBlankFrame(frameSize, true) == IMemoryPagePolicy::AllocationStatus::kSuccess;
			auto* top = a_stack->top;
			if (!frameOk || !top) {
				post("Failed to create and put frame %u data for stack %u", i, stackID); // a null top after a successful push does not stop the loop
				continue;
			}

			bool                   frameLoaded = true;
			BSTSmartPointer<Stack> stackRef(a_stack);
			frameOk = ReadStackFrame(top, a_storage, &stackRef, i, &frameLoaded);
			if (!frameOk || !frameLoaded) {
				post("Failed to load frame %u data for stack %u from save game", i, stackID);
				*a_bOk = false;
			}
		}

		if (frameOk && (flags & 2) != 0) {
			const bool created = CreateEmptyTasklet(a_stack, a_stack->owningTasklet); // IVMSaveLoadInterface slot 0x16
			if (!created || !a_stack->owningTasklet) {
				frameOk = false;
				post("Failed to create and set up tasklet for stack %u while loading from save game", stackID);
			} else {
				frameOk = ReadCodeTasklet(a_stack->owningTasklet.get(), a_storage);
			}
		}

		return frameOk;
	}


	// sub_141256440 - reads one suspended stack: the stack it belongs to and the pending call if it has one
	bool VirtualMachine::ReadSuspendedStack(SuspendedStack& a_suspended, LoadStorageWrapper* a_storage, bool* a_bOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint32_t stackID = 0;
		bool          ok = a_storage->ReadValue(stackID) == ErrorCode::kSuccess;

		// runs even after a failed read, with id 0; a_suspended.stack is always overwritten
		*a_bOk = GetStackByID(stackID, a_suspended.stack) && a_suspended.stack != nullptr && *a_bOk;

		if (ok) {
			std::uint8_t hasQuery = 0;
			ok = a_storage->ReadValue(hasQuery) == ErrorCode::kSuccess;
			if (ok && hasQuery != 0) {
				return ReadFuncCallQuery(a_storage, a_bOk, a_suspended.funcCallQuery); // a tail call in the original: its result is returned as is, no null check
			}
		}

		a_suspended.funcCallQuery = nullptr;
		return ok;
	}


	// sub_141242210 - Array::Load: fills the elements of an array that already has its saved length. A null array consumes nothing
	bool VirtualMachine::ReadArrayElements(Array* a_array, LoadStorageWrapper* a_storage, bool* a_bArrayOk)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		if (a_array == nullptr) {
			return true;
		}

		bool ok = true;
		for (std::uint32_t i = 0; i < a_array->size(); ++i) {
			Variable element;
			ok = element.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bArrayOk);
			if (!ok) {
				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to read element data for element %u in array 0x%X from save", i, static_cast<std::uint32_t>(GetArraySaveID(a_array)));
				FormatAndPostMessage(message, Severity::kError);
				break;
			}

			(*a_array)[i] = element;
		}

		return ok;
	}
}