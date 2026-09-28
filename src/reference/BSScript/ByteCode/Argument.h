#pragma once
#include "../Internal/BSBitReader.h"

namespace Source::BSScript::ByteCode
{
	using namespace RE;
#pragma pack(push, 4)
	struct Argument
	{
		enum class Type : std::uint32_t
		{
			kNone = 0,
			kIdentifier, // Identifier of object variables (Forms, Actors, etc.)
			kString,
			kInt,
			kFloat,
			kBool,
			kLocalVarIdx,  // index of local variable in function
			kMemberVarIdx, // index of member variable in script instance
		};

		static_assert(sizeof(Type) == 0x4);

		union Value
		{
			int i;
			float f;
			bool b;
			std::uint32_t idx;
			BSFixedString string;

			~Value() {};
		};

		static_assert(sizeof(Value) == 0x8);

		Argument();

		~Argument();

		bool ReadFromBitStream(Internal::BSBitReader& reader, std::uint32_t localVarBitCount, std::uint32_t memberVarBitCount);

	private:
		void Reset();
		// members
		Type type;   // 00
		Value value; // 04
	};

	static_assert(sizeof(Argument) == 0xC);
#pragma pack(pop)
}