#include "SuspendedStack.h"

#include "IFuncCallQuery.h"
#include "reference/BSScript/Internal/VirtualMachine.h"

namespace Source::Storage::BSScript::Internal
{
	bool SuspendedStack::Write(const SaveContext& a_context) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		const bool hasQuery = funcCallQuery != nullptr;

		const bool ok = a_context.storage->WriteValue(stack->stackID) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue(static_cast<std::uint8_t>(hasQuery)) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		return !hasQuery || As<IFuncCallQuery>(*funcCallQuery).Write(a_context);
	}

	bool SuspendedStack::Read(const LoadContext& a_context, bool* a_ok)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		std::uint32_t stackIDRead = 0;
		bool          ok = a_context.storage->ReadValue(stackIDRead) == ErrorCode::kSuccess;

		// Also after a failed read, with ID 0. The stack is always overwritten
		*a_ok = a_context.vm->GetStackByID(stackIDRead, stack) && stack != nullptr && *a_ok;

		if (ok) {
			std::uint8_t hasQuery = 0;
			ok = a_context.storage->ReadValue(hasQuery) == ErrorCode::kSuccess;
			if (ok && hasQuery != 0) {
				return IFuncCallQuery::Read(a_context, a_ok, funcCallQuery);  // A tail call in the original: its result is returned as it is, without a null check
			}
		}

		funcCallQuery = nullptr;
		return ok;
	}
}
