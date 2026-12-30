#include "IFuncCallQuery.h"

#include "reference/Storage/BSScript/Variable.h"
#include "reference/Storage/BSScript/WritableStringTable.h"

namespace Source::Storage::BSScript::Internal
{
	void IFuncCallQuery::RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable) const
	{
		using CallType = RE::BSScript::Internal::IFuncCallQuery::CallType;

		auto& stringTable = As<WritableStringTable>(a_stringTable);

		CallType                                          callType = CallType::kMember;
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> functionTypeInfo;
		RE::BSFixedString                                 name("");  // The original copies the interned empty string
		RE::BSScript::Variable                            object;
		RE::BSScrapArray<RE::BSScript::Variable>          args;

		const bool ok = GetFunctionCallInfo(callType, functionTypeInfo, name, object, args);

		if (functionTypeInfo) {
			stringTable.RegisterString(functionTypeInfo->name);
		}
		stringTable.RegisterString(name);

		As<Variable>(object).RegisterStrings(a_stringTable);  // Always, even when the call info could not be read
		if (ok) {
			for (auto& arg : args) {
				As<Variable>(arg).RegisterStrings(a_stringTable);
			}
		}
	}

	bool IFuncCallQuery::Write(const SaveContext& a_context) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using CallType = RE::BSScript::Internal::IFuncCallQuery::CallType;

		auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

		CallType                                          callType = CallType::kMember;
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectType;
		RE::BSFixedString                                 name("");  // The original copies the interned empty string
		RE::BSScript::Variable                            self;
		RE::BSScrapArray<RE::BSScript::Variable>          args;

		if (!GetFunctionCallInfo(callType, objectType, name, self, args) ||
			a_context.storage->WriteValue(static_cast<std::uint8_t>(callType)) != ErrorCode::kSuccess) {
			return false;
		}

		const RE::BSFixedString objectTypeName = objectType ? objectType->name : RE::BSFixedString("");  // The empty string when there is no type
		if (!stringTable.WriteIndex(a_context.storage, objectTypeName) ||
			!stringTable.WriteIndex(a_context.storage, name) ||
			!As<Variable>(self).Write(a_context) ||
			a_context.storage->WriteValue<std::uint32_t>(args.size()) != ErrorCode::kSuccess) {
			return false;
		}

		for (auto& arg : args) {
			if (!As<Variable>(arg).Write(a_context)) {
				return false;
			}
		}
		return true;
	}
}
