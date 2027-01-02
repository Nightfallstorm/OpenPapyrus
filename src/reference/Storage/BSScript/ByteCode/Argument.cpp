#include "Argument.h"

#include "reference/Storage/BSScript/ReadableStringTable.h"
#include "reference/Storage/BSScript/WritableStringTable.h"

namespace Source::Storage::BSScript::ByteCode
{
	bool Argument::Write(const SaveContext& a_context) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using Type = RE::BSScript::ByteCode::Argument::Type;

		const auto kind = GetType();
		if (a_context.storage->WriteValue(static_cast<std::uint8_t>(kind)) != ErrorCode::kSuccess) {
			return false;
		}

		switch (kind) {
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

	bool Argument::Read(const LoadContext& a_context)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		static_cast<RE::BSScript::ByteCode::Argument&>(*this) = RE::BSScript::ByteCode::Argument();

		auto& strings = As<ReadableStringTable>(*a_context.stringTable);

		std::uint8_t kind = 0;
		if (a_context.storage->ReadValue(kind) != ErrorCode::kSuccess) {
			return false;
		}

		switch (kind) {
		case 0:  // None
			return true;
		case 1:  // Identifier
			{
				RE::BSFixedString name("");
				const bool        ok = strings.ReadString(a_context.storage, name);
				SetIdentifier(name);  // Assigned after a failed read as well, as in the original
				return ok;
			}
		case 2:  // String
			{
				RE::BSFixedString text("");
				const bool        ok = strings.ReadString(a_context.storage, text);
				SetString(text);
				return ok;
			}
		case 3:  // Int
			{
				std::int32_t number = 0;
				const bool   ok = a_context.storage->ReadValue(number) == ErrorCode::kSuccess;
				SetInt(number);
				return ok;
			}
		case 4:  // Float
			{
				std::uint32_t bits = 0;
				const bool    ok = a_context.storage->ReadValue(bits) == ErrorCode::kSuccess;
				SetFloat(std::bit_cast<float>(bits));
				return ok;
			}
		case 5:  // Bool
			{
				std::uint8_t flag = 0;
				const bool   ok = a_context.storage->ReadValue(flag) == ErrorCode::kSuccess;
				SetBool(flag != 0);
				return ok;
			}
		default:  // 6 and 7 (variable indices) are never written, and anything above is invalid
			return false;
		}
	}
}
