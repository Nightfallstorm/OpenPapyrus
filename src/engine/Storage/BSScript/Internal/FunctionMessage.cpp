#include "FunctionMessage.h"

#include "IFuncCallQuery.h"

namespace Engine::Storage::BSScript::Internal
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
}
