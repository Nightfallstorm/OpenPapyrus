#pragma once

// TODO: New Type for CLIB-NG?

namespace Source::BSScript::Internal
{
	struct LinkedType
	{
		// members
		byte unk1;
		BSFixedString className;
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> parentTypeInfo;
		uint32_t userFlags;
		BSTScrapHashMap<BSFixedString, std::byte> userFlagMap;
		BSFixedString docString;
		BSTScrapHashMap<UnkKey, UnkValue> unkHashMap2;
		BSTScrapHashMap<UnkKey, UnkValue> unk12;
		BSTScrapHashMap<UnkKey, UnkValue> unk13;
		BSTScrapHashMap<UnkKey, UnkValue> unk14;
		BSTScrapHashMap<UnkKey, UnkValue> unk15;
		BSTScrapHashMap<UnkKey, UnkValue> unk16;
		BSTScrapHashMap<UnkKey, UnkValue> unk17;
		BSFixedString autoStateName;
		BSTScrapHashMap<UnkKey, UnkValue> unk18;
	};

	// 1E0 according to constructor, no explicit size confirmation
	static_assert(sizeof(LinkedType) == 0x1E0);
}