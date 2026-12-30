#include "Stack.h"

#include "StackFrame.h"
#include "Variable.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Internal/VirtualMachine.h"

namespace Source::Storage::BSScript
{
	void Stack::RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::ErrorLogger* a_logger)
	{
		As<Variable>(returnValue).RegisterStrings(a_stringTable);

		for (auto* frame = top; frame != nullptr; frame = frame->previousFrame) {
			As<StackFrame>(*frame).RegisterStrings(a_stringTable, a_logger);
		}
	}

	bool Stack::WriteTableEntry(const SaveContext& a_context, RE::VMStackID a_stackID, bool a_waitingOnLatent)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		const bool ok = a_context.storage->WriteValue(a_stackID) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue(static_cast<std::uint8_t>(a_waitingOnLatent ? 1 : 0)) == ErrorCode::kSuccess;
		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write stack table entry for stack %u to save game", static_cast<unsigned>(a_stackID));
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool Stack::Write(const SaveContext& a_context, RE::VMStackID a_stackID, RE::BSScript::Stack* a_stack, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		if (!a_stack) {
			const bool ok = a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess && WriteNullBody(a_context, a_callbackSaveInterface);
			if (!ok) {
				PostSaveMessage(a_context, "Failed to write Null stack to save game", RE::BSScript::ErrorLogger::Severity::kError);
				return false;
			}
			PostSaveMessage(a_context, "Null stack written to save game", RE::BSScript::ErrorLogger::Severity::kWarning);
			return true;
		}

		const bool ok = a_context.storage->WriteValue(a_stack->stackID) == ErrorCode::kSuccess &&
		                As<Stack>(*a_stack).WriteBody(a_context, a_callbackSaveInterface);
		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write stack %u to save game", static_cast<unsigned>(a_stackID));
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool Stack::WriteBody(const SaveContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		std::uint8_t flags = 0;
		if (nextStack) {
			flags |= 1;
		}
		if (owningTasklet) {
			flags |= 2;
		}

		const bool ok = a_context.storage->WriteValue(static_cast<std::uint8_t>(state.get())) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue(static_cast<std::uint8_t>(freezeState.get())) == ErrorCode::kSuccess &&
		                As<Variable>(returnValue).Write(a_context) &&
		                a_context.storage->WriteValue(flags) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue(static_cast<std::uint8_t>(stackType.get())) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		if (nextStack && a_context.storage->WriteValue(nextStack->stackID) != ErrorCode::kSuccess) {
			return false;
		}

		if (!a_callbackSaveInterface->SaveCallback(a_context.storage, callback) ||
			a_context.storage->WriteValue(frames) != ErrorCode::kSuccess) {
			return false;
		}

		if (frames != 0) {
			const auto postMismatch = [&](const char* a_detail) {
				char message[1024];
				std::snprintf(message, sizeof(message), "Internal stack frame count doesn't match actual frame count (%s) in stack %u", a_detail, static_cast<std::uint32_t>(stackID));
				PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
			};

			RE::BSScrapArray<RE::BSScript::StackFrame*> frameArray;
			frameArray.resize(frames);

			auto index = frames;
			auto frame = top;
			while (frame && index > 0) {  // The top frame is the newest, so the array reads oldest first
				frameArray[--index] = frame;
				frame = frame->previousFrame;
			}
			if (index != 0) {
				postMismatch("internal count too big");
				return false;
			}
			if (frame) {
				postMismatch("internal count too small");
				return false;
			}

			for (std::uint32_t i = 0; i < frameArray.size(); ++i) {
				if (!As<StackFrame>(*frameArray[i]).Write(a_context, stackID, i)) {
					return false;
				}
			}
		}

		// The tasklet's resume reason, the last byte of the body
		return !owningTasklet || a_context.storage->WriteValue(static_cast<std::uint8_t>(owningTasklet->resumeReason.get())) == ErrorCode::kSuccess;
	}

	bool Stack::WriteNullBody(const SaveContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		const RE::BSScript::Variable none;
		const bool                   ok = a_context.storage->WriteValue<std::uint8_t>(0) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue<std::uint8_t>(0) == ErrorCode::kSuccess &&
		                As<Variable>(none).Write(a_context) &&
		                a_context.storage->WriteValue<std::uint8_t>(0) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue<std::uint8_t>(0) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> noFunctor;
		return a_callbackSaveInterface->SaveCallback(a_context.storage, noFunctor) &&
		       a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess;  // No frames
	}

	bool Stack::ReadTableEntry(const LoadContext& a_context, RE::VMStackID& a_stackID, bool& a_waitingOnLatent)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		std::uint8_t waiting = 0;
		const bool   ok = a_context.storage->ReadValue(a_stackID) == ErrorCode::kSuccess && a_context.storage->ReadValue(waiting) == ErrorCode::kSuccess;
		a_waitingOnLatent = waiting != 0;
		if (!ok) {
			PostLoadMessage(a_context, "Unable to load stack table entry from save game", RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool Stack::ReadBody(const LoadContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface, bool* a_stackOk)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using Severity = RE::BSScript::ErrorLogger::Severity;

		const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

		const auto id = static_cast<std::uint32_t>(stackID);

		// The original shares one byte between the state, freeze state and stack type, and stores each field unconditionally. `ReadValue` only assigns on success,
		// so a failed read leaves the previous value, as in the original
		std::uint8_t value = 0;
		bool         ok = a_context.storage->ReadValue(value) == ErrorCode::kSuccess;
		state = static_cast<State>(value);
		ok = ok && value < 9;

		if (ok) {
			ok = a_context.storage->ReadValue(value) == ErrorCode::kSuccess && value < 3;
		}
		freezeState = static_cast<FreezeState>(value);

		if (ok) {
			ok = As<Variable>(returnValue).Read(a_context, a_stackOk);
		}

		std::uint8_t flags = 0;
		if (ok) {
			ok = a_context.storage->ReadValue(flags) == ErrorCode::kSuccess &&
			     a_context.storage->ReadValue(value) == ErrorCode::kSuccess && value < 3;
		}
		stackType = static_cast<StackType>(value);

		if ((flags & 1) == 0) {
			nextStack = nullptr;
		} else {
			std::uint32_t nextStackID = 0;
			ok = ok && a_context.storage->ReadValue(nextStackID) == ErrorCode::kSuccess;
			*a_stackOk = a_context.vm->GetStackByID(nextStackID, nextStack) && *a_stackOk;  // Also after a failed read, with ID 0
		}

		ok = ok && a_callbackSaveInterface->LoadCallback(a_context.storage, a_stackOk, callback);

		std::uint32_t frameCount = 0;
		bool          frameOk = ok && a_context.storage->ReadValue(frameCount) == ErrorCode::kSuccess;  // Stays 0 when the read fails

		std::uint32_t frameSize = 0;  // Keeps its previous value when a read fails, as in the original
		for (std::uint32_t i = 0; i < frameCount && frameOk; ++i) {
			frameOk = a_context.storage->ReadValue(frameSize) == ErrorCode::kSuccess;
			if (!frameOk) {
				PostLoadMessageF(a_context, Severity::kError, "Failed read frame %u size for stack %u from save game", i, id);
				continue;
			}

			frameOk = PushBlankFrame(frameSize, true) == RE::BSScript::IMemoryPagePolicy::AllocationStatus::kSuccess;
			if (!frameOk || !top) {
				PostLoadMessageF(a_context, Severity::kError, "Failed to create and put frame %u data for stack %u", i, id);  // A null top after a successful push does not stop the loop
				continue;
			}

			bool frameLoaded = true;
			frameOk = As<StackFrame>(*top).Read(a_context, i, &frameLoaded);
			if (!frameOk || !frameLoaded) {
				PostLoadMessageF(a_context, Severity::kError, "Failed to load frame %u data for stack %u from save game", i, id);
				*a_stackOk = false;
			}
		}

		if (frameOk && (flags & 2) != 0) {
			const bool created = a_context.vm->CreateEmptyTasklet(this, owningTasklet);
			if (!created || !owningTasklet) {
				frameOk = false;
				PostLoadMessageF(a_context, Severity::kError, "Failed to create and set up tasklet for stack %u while loading from save game", id);
			} else {
				// The tasklet's resume reason, the last byte of the body. Stored for an invalid byte as well, as in the original
				std::uint8_t reason = 0;
				const bool   reasonRead = a_context.storage->ReadValue(reason) == ErrorCode::kSuccess;
				owningTasklet->resumeReason = static_cast<RE::BSScript::Internal::CodeTasklet::ResumeReason>(reason);
				frameOk = reasonRead && reason < 6;
			}
		}

		return frameOk;
	}
}
