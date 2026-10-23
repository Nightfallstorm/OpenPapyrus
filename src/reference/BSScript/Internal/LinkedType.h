#pragma once

// TODO: New Type for CLIB-NG?

namespace Source::BSScript::Internal
{
	using namespace RE;
	struct LinkedType
	{
		~LinkedType();

		// members
		bool valid;
		BSFixedString className;
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> parentTypeInfo;
		uint32_t userFlags;
		BSTScrapHashMap<BSFixedString, std::byte> userFlagMap;
		BSFixedString docString;
		BSTScrapHashMap<BSFixedString, RE::BSScript::TypeInfo> variableTypeMap;
		BSTScrapHashMap<BSFixedString, uint64_t> variableFlagsMap;
		BSTScrapHashMap<BSFixedString, uint32_t> variableSlotMap;
		BSTScrapHashMap<UnkKey, UnkValue> properties;
		BSTScrapHashMap<BSFixedString, BSTSmartPointer<RE::BSScript::IFunction>> staticFunctions;
		BSTScrapHashMap<UnkKey, UnkValue> unk16;
		BSTScrapHashMap<BSFixedString, UnkValue> unk17;
		BSFixedString autoStateName;
		BSTScrapHashMap<BSFixedString, RE::BSScript::Variable> initialValueMap;
	};

	// 1E0 according to constructor, no explicit size confirmation
	static_assert(sizeof(LinkedType) == 0x1E0);
}