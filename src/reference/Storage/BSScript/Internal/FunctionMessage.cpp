#include "FunctionMessage.h"

#include "IFuncCallQuery.h"
#include "reference/BSScript/Internal/VirtualMachine.h"

namespace Source::Storage::BSScript::Internal
{
	bool FunctionMessage::Write(const SaveContext& a_context) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		const bool hasQuery = funcQuery != nullptr;

		const bool ok = a_context.storage->WriteValue(static_cast<std::uint8_t>(type)) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue(stack->stackID) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue(static_cast<std::uint8_t>(hasQuery)) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		return !hasQuery || As<IFuncCallQuery>(*funcQuery).Write(a_context);
	}

	bool FunctionMessage::Read(const LoadContext& a_context, bool* a_ok)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		std::uint8_t messageType = 0;
		bool         ok = a_context.storage->ReadValue(messageType) == ErrorCode::kSuccess;  // Stays 0 when the read fails
		type = static_cast<Type>(messageType);                                               // Stored after a failed read as well, as in the original
		ok = ok && messageType < 3;

		std::uint32_t stackIDRead = 0;
		ok = ok && a_context.storage->ReadValue(stackIDRead) == ErrorCode::kSuccess;

		*a_ok = a_context.vm->GetStackByID(stackIDRead, stack) && *a_ok;  // Also after failed reads, with ID 0

		if (ok) {
			std::uint8_t hasQuery = 0;
			ok = a_context.storage->ReadValue(hasQuery) == ErrorCode::kSuccess;
			if (ok && hasQuery != 0) {
				// The query is not cleared first, reading it releases the old one
				const bool loaded = IFuncCallQuery::Read(a_context, a_ok, funcQuery);
				return loaded && funcQuery != nullptr;
			}
		}

		funcQuery = nullptr;
		return ok;
	}
}
