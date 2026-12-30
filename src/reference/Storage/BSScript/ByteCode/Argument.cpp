#include "Argument.h"

#include "reference/Storage/BSScript/WritableStringTable.h"

namespace Source::Storage::BSScript::ByteCode
{
	bool Argument::Write(const SaveContext& a_context) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using Type = RE::BSScript::ByteCode::Argument::Type;

		const auto type = GetType();
		if (a_context.storage->WriteValue(static_cast<std::uint8_t>(type)) != ErrorCode::kSuccess) {
			return false;
		}

		switch (type) {
		case Type::kNone:
			return true;
		case Type::kIdentifier:
		case Type::kString:
			return As<WritableStringTable>(*a_context.stringTable).WriteIndex(a_context.storage, GetString());
		case Type::kInt:
			return a_context.storage->WriteValue(GetInt()) == ErrorCode::kSuccess;
		case Type::kFloat:
			return a_context.storage->WriteValue(GetFloat()) == ErrorCode::kSuccess;
		case Type::kBool:
			return a_context.storage->WriteValue(static_cast<std::uint8_t>(GetBool() ? 1 : 0)) == ErrorCode::kSuccess;
		default:  // Local and member variable indices never survive the unlinking, which turned them into identifiers
			return false;
		}
	}
}
