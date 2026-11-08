#pragma once

// TODO: New Type for CLIB-NG?

namespace Source::BSScript::Internal
{
	using namespace RE;

	struct LinkedType
	{
		~LinkedType() = default;

		// members
		bool                                                                                                       valid;
		BSFixedString                                                                                              className;
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo>                                                              parentTypeInfo;
		uint32_t                                                                                                   userFlags;
		BSTScrapHashMap<BSFixedString, std::byte>                                                                  userFlagMap;
		BSFixedString                                                                                              docString;
		BSTScrapHashMap<BSFixedString, RE::BSScript::TypeInfo>                                                     variableTypeMap;
		BSTScrapHashMap<BSFixedString, uint64_t>                                                                   variableFlagsMap;
		BSTScrapHashMap<BSFixedString, uint32_t>                                                                   variableSlotMap;
		BSTScrapHashMap<BSFixedString, RE::BSScript::PropertyTypeInfo>                                             propertiesMap;
		BSTScrapHashMap<BSFixedString, BSTSmartPointer<RE::BSScript::IFunction> >                                  staticFunctionsMap;
		BSTScrapHashMap<BSFixedString, BSTSmartPointer<RE::BSScript::IFunction> >                                  memberFunctionsMap;
		BSTScrapHashMap<BSFixedString, BSTScrapHashMap<BSFixedString, BSTSmartPointer<RE::BSScript::IFunction> > > stateMap;
		BSFixedString                                                                                              autoStateName;
		BSTScrapHashMap<BSFixedString, RE::BSScript::Variable>                                                     initialValuesMap;
	};

	// 1E0 according to constructor, no explicit size confirmation
	static_assert(sizeof(LinkedType) == 0x1E0);
}