#include "Argument.h"

namespace Source::BSScript::ByteCode
{
	Argument::Argument() :
		type(Type::kNone), value(0)
	{
		value.p = nullptr;
	}

	Argument::~Argument()
	{
		Reset();
	}

	void Argument::Reset()
	{
		if (type == Type::kIdentifier || type == Type::kString) {
			value.string.~BSFixedString();
		}
		value.p = nullptr;
		type = Type::kNone;
	}

	bool Argument::IsIdentifier() const
	{
		return type == Type::kIdentifier;
	}

	Argument::Type Argument::GetType() const
	{
		return type;
	}

	BSFixedString Argument::GetString() const
	{
		assert(type == Type::kString || type == Type::kIdentifier);
		return value.string;
	}

	std::int32_t Argument::GetInt() const
	{
		assert(type == Type::kInt);
		return value.i;
	}

	float Argument::GetFloat() const
	{
		assert(type == Type::kFloat);
		return value.f;
	}

	bool Argument::GetBool() const
	{
		assert(type == Type::kBool);
		return value.b;
	}

	[[nodiscard]] std::uint32_t Argument::GetLocalVarIdx() const
	{
		assert(type == Type::kLocalVarIdx);
		return value.idx;
	}

	[[nodiscard]] std::uint32_t Argument::GetMemberVarIdx() const
	{
		assert(type == Type::kMemberVarIdx);
		return value.idx;
	}

	void Argument::SetLocalVarIdx(const std::uint32_t idx)
	{
		Reset();
		type = Type::kLocalVarIdx;
		value.idx = idx;
	}

	void Argument::SetMemberVarIdx(const std::uint32_t idx)
	{
		Reset();
		type = Type::kMemberVarIdx;
		value.idx = idx;
	}

	// Read the "Type" from the stream, then read variable amount of bits for the value
	bool Argument::ReadFromBitStream(Internal::BSBitReader& reader, std::uint32_t localVarBitCount, std::uint32_t memberVarBitCount)
	{
		const auto rawType = static_cast<Type>(reader.readRawBits(3));

		if (rawType > Type::kMemberVarIdx) {
			// Unexpected type value
			return false;
		}

		Reset();

		type = rawType;

		switch (type) {
		case Type::kNone:
		{
			// Nothing to do for None
			break;
		}
		case Type::kIdentifier:
		case Type::kString:
		{
			// Read 62 bits to establish the string ptr, than shift it to a full 64-bit pointer
			// Consequently, this means all strings have to be 4-byte aligned which is the case anyway
			const auto* stringPtr = reinterpret_cast<const char*>(reader.readRawBits(62) << 2);
			value.string = stringPtr;
			break;
		}
		case Type::kInt:
		{
			/* Freaky bit math, Integers are variable packed in 3 different types
			 * 5-bit int (5 bits with 6th being `0`) -> 6 bits read (5 bit value)
			 * 13-bit int (5 bits, ignore 6th "flag" bit, 8 more bits, with final bit being `0`) -> 15 bits read (13 bit value)
			 * 32-bit int (5 bits, ignore 6th "flag" bit, 8 more bits, ignore 13th "flag" bit, 19 more bits) -> 34 bits read (32 bit value)
			 */

			auto acquiredPackedInt = [&reader] {
				uint32_t encodedValue = reader.readRawBits(6);
				if (encodedValue & 0x20) // 5-bit int
					return encodedValue & 0x1F;

				encodedValue |= reader.readRawBits(9) << 5;
				if (encodedValue & 0x2000) // 13-bit int
					return encodedValue & 0x1FFF;

				encodedValue |= reader.readRawBits(19) << 13; // 32-bit int
				return encodedValue;                          // full 32 bits, terminal stage
			};

			const auto encodedInt = acquiredPackedInt();

			// Zigzag to decode the unsigned int to signed int value - required due to variable-packed ints, as negative
			// ints can be small as well instead of the negative bit flag being at the very end of a full INT 32-bit type
			const int32_t decodedInt = (encodedInt & 1) ? ~(int32_t)(encodedInt >> 1) : (int32_t)(encodedInt >> 1);

			value.i = decodedInt;
			break;
		}
		case Type::kFloat:
		{
			value.f = std::bit_cast<float>(static_cast<uint32_t>(reader.readRawBits(32)));
			break;
		}
		case Type::kBool:
		{
			value.b = reader.readRawBits(1);
			break;
		}
		case Type::kLocalVarIdx:
		{
			value.idx = reader.readRawBits(localVarBitCount);
			break;
		}

		case Type::kMemberVarIdx:
		{
			value.idx = reader.readRawBits(memberVarBitCount);
			break;
		}
		}

		return true;
	}

	// Same as ReadFromBitStream, but skips instead
	void Argument::SkipFromBitStream(Internal::BSBitReader& reader, std::uint32_t localVarBitCount, std::uint32_t memberVarBitCount)
	{
		const auto rawType = static_cast<Argument::Type>(reader.readRawBits(3));

		if (rawType > Type::kMemberVarIdx) {
			// Unexpected type value
			return;
		}

		switch (rawType) {
		case Type::kNone:
		{
			// Nothing to do for None
			break;
		}
		case Type::kIdentifier:
		case Type::kString:
		{
			reader.readRawBits(62);
			break;
		}
		case Type::kInt:
		{
			/* Freaky bit math, Integers are variable packed in 3 different types
			 * 5-bit int (5 bits with 6th being `0`) -> 6 bits read (5 bit value)
			 * 13-bit int (5 bits, ignore 6th "flag" bit, 8 more bits, with final bit being `0`) -> 15 bits read (13 bit value)
			 * 32-bit int (5 bits, ignore 6th "flag" bit, 8 more bits, ignore 13th "flag" bit, 19 more bits) -> 34 bits read (32 bit value)
			 */
			auto acquiredPackedInt = [&reader] {
				uint32_t encodedValue = reader.readRawBits(6);
				if (encodedValue & 0x20) // 5-bit int
					return encodedValue & 0x1F;

				encodedValue |= reader.readRawBits(9) << 5;
				if (encodedValue & 0x2000) // 13-bit int
					return encodedValue & 0x1FFF;

				encodedValue |= reader.readRawBits(19) << 13; // 32-bit int
				return encodedValue;                          // full 32 bits, terminal stage
			};

			acquiredPackedInt();
			break;
		}
		case Type::kFloat:
		{
			reader.readRawBits(32);
			break;
		}
		case Type::kBool:
		{
			reader.readRawBits(1);
			break;
		}
		case Type::kLocalVarIdx:
		{
			reader.readRawBits(localVarBitCount);
			break;
		}

		case Type::kMemberVarIdx:
		{
			reader.readRawBits(memberVarBitCount);
			break;
		}
		}
	}
}