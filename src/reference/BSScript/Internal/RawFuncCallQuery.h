#pragma once

#include "../ObjectTypeInfo.h"

namespace Source::BSScript::Internal
{
	using namespace RE;
	using namespace RE::BSScript;

	class RawFuncCallQuery : public RE::BSScript::Internal::IFuncCallQuery
	{
	public:
		~RawFuncCallQuery() override = default;

		explicit RawFuncCallQuery(CallType callType, const BSTSmartPointer<ObjectTypeInfo>& objType, BSFixedString name, Variable& self, const BSScrapArray<Variable>& a_args);

		// override (IFuncCallQuery)
		bool GetFunctionCallInfo(CallType& a_callType, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_objType, BSFixedString& a_name, Variable& a_obj, BSScrapArray<Variable>& a_arg) override;  // 01

		// members
		CallType                        callType; // 10
		std::uint32_t                   pad14;    // 14
		BSTSmartPointer<ObjectTypeInfo> objType;  // 18
		BSFixedString                   name;     // 20
		Variable                        self;     // 28
		BSTArray<Variable>              args;     // 38

		TES_HEAP_REDEFINE_NEW()
	};
	static_assert(sizeof(RawFuncCallQuery) == 0x50);
}
inline RE::BSScript::Internal::IFuncCallQuery::~IFuncCallQuery() = default;
