#include "SuspendedStack.h"

#include "IFuncCallQuery.h"

namespace Engine::Storage::BSScript::Internal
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
}
