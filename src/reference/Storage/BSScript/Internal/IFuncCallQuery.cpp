#include "IFuncCallQuery.h"

#include "reference/BSScript/Internal/RawFuncCallQuery.h"
#include "reference/Storage/BSScript/ReadableStringTable.h"
#include "reference/Storage/BSScript/Variable.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Internal/VirtualMachine.h"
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

	bool IFuncCallQuery::Read(const LoadContext& a_context, bool* a_ok, RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>& a_out)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using CallType = RE::BSScript::Internal::IFuncCallQuery::CallType;

		const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

		auto& strings = As<ReadableStringTable>(*a_context.stringTable);

		a_out = nullptr;

		std::uint8_t callType = 0;
		bool         ok = a_context.storage->ReadValue(callType) == ErrorCode::kSuccess && callType < 4;

		RE::BSFixedString                                 typeName("");
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectType;
		ok = ok && strings.ReadString(a_context.storage, typeName);
		if (!typeName.empty()) {
			// A type that cannot be found is not a failure of the stream, it only clears the caller's flag
			*a_ok = a_context.vm->GetScriptObjectType1(typeName, objectType) && objectType && *a_ok;
		}

		RE::BSFixedString functionName("");
		ok = ok && strings.ReadString(a_context.storage, functionName);

		RE::BSScript::Variable self;
		ok = ok && As<Variable>(self).Read(a_context, a_ok);

		std::uint32_t argCount = 0;
		ok = ok && a_context.storage->ReadValue(argCount) == ErrorCode::kSuccess;  // Stays 0 when the read fails

		RE::BSScrapArray<RE::BSScript::Variable> args;
		args.reserve(argCount);
		RE::BSScript::Variable arg;
		for (std::uint32_t i = 0; i < argCount && ok; ++i) {
			ok = As<Variable>(arg).Read(a_context, a_ok);
			args.push_back(arg);  // Added even when the read failed, as in the original. The array is dropped then
		}

		if (ok) {
			a_out = RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>(
				new Source::BSScript::Internal::RawFuncCallQuery(static_cast<CallType>(callType), objectType, functionName, self, args));
		}
		return ok;
	}
}
