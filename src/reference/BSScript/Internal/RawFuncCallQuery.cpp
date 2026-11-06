#include "RawFuncCallQuery.h"

#include <utility>

#include "reference/Stub.h"

namespace Source::BSScript::Internal
{
	RawFuncCallQuery::RawFuncCallQuery(const CallType a_callType, const BSTSmartPointer<ObjectTypeInfo>& a_objType, BSFixedString name, Variable& a_self, const BSScrapArray<Variable>& a_args) :
		callType(a_callType), objType(a_objType), name(std::move(name)), self(a_self)
	{
		args.clear();
		for (const auto& arg : a_args) {
			args.push_back(arg);
		}
	}

#undef GetObject

	bool RawFuncCallQuery::GetFunctionCallInfo(CallType& a_callType, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_objType, BSFixedString& a_name, Variable& a_obj, BSScrapArray<Variable>& a_arg) const
	{
		a_callType = callType;
		a_objType = objType;
		a_name = name;
		a_obj = self;
		if (args.empty()) {
			return true;
		}
		a_arg.clear();
		a_arg.reserve(args.size());
		for (const auto& arg : args) {
			a_arg.push_back(arg);
		}
		return true;
	}
}