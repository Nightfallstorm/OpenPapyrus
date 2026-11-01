#include "Util.h"

#include "reference/Stub.h"

namespace Source::BSScript
{
	class IVirtualMachine;

	void FormatAndPostError(RE::BSScript::ErrorLogger* a_logger, const RE::BSTSmartPointer<RE::BSScript::Stack>& a_stack, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...)
	{
		constexpr auto MAX_MESSAGE_SIZE = 0x400;
		char rawMessage[MAX_MESSAGE_SIZE];
		char formattedMessage[MAX_MESSAGE_SIZE];

		va_list args;
		va_start(args, format);
		vsnprintf(rawMessage, sizeof(rawMessage), format, args);
		va_end(args);

		CALL(REL::VariantID(97701, 104444, 0x12a1560).offset(), void, RE::BSScript::Stack* a_stack, char*, RE::BSScript::ErrorLogger::Severity a_severity, char*, size_t)(
	a_stack.get(), rawMessage, a_severity, formattedMessage, MAX_MESSAGE_SIZE);
		a_logger->PostErrorImpl(formattedMessage, a_severity);
	}

	void FormatAndPostErrorNoStack(RE::BSScript::ErrorLogger* a_logger, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...)
	{
		constexpr auto MAX_MESSAGE_SIZE = 0x400;
		char message[MAX_MESSAGE_SIZE];

		va_list args;
		va_start(args, format);
		vsnprintf(message, sizeof(message), format, args);
		va_end(args);

		a_logger->PostErrorImpl(message, a_severity);
	}

	// TODO: Could be part of `Variable`/`TypeInfo` instead of here in utils
	bool FormatTypeName(const RE::BSScript::TypeInfo& a_type, RE::BSFixedString& a_outTypeName)
	{
		switch (a_type.GetUnmangledRawType()) {
		case RE::BSScript::TypeInfo::RawType::kNone:
		{
			a_outTypeName = "None";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kObject:
		{
			auto typeInfo = a_type.GetTypeInfo();
			if (typeInfo != nullptr) {
				a_outTypeName = typeInfo->name;
			} else {
				a_outTypeName = "<bad_type>";
			}
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kString:
		{
			a_outTypeName = "String";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kInt:
		{
			a_outTypeName = "Int";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kFloat:
		{
			a_outTypeName = "Float";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kBool:
		{
			a_outTypeName = "Bool";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kNoneArray:
		{
			a_outTypeName = "<bad_type>";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kObjectArray:
		{
			auto typeInfo = a_type.GetTypeInfo();
			if (typeInfo != nullptr) {
				a_outTypeName = typeInfo->name;
			} else {
				a_outTypeName = "<bad_type>";
			}
			a_outTypeName = std::string(a_outTypeName) + "[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kStringArray:
		{
			a_outTypeName = "String[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kIntArray:
		{
			a_outTypeName = "Int[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kFloatArray:
		{
			a_outTypeName = "Float[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kBoolArray:
		{
			a_outTypeName = "Bool[]";
			return true;
			break;
		}
		default:
		{
			a_outTypeName = "<bad_type>";
			return false;
			break;
		}
		}
	}

	bool FormatVariableTypeName(const RE::BSScript::Variable& a_variable, RE::BSFixedString& a_outTypeName)
	{
		return FormatTypeName(a_variable.GetType(), a_outTypeName);
	}

	void FormatVariableValueName(const RE::BSScript::Variable& a_variable, [[maybe_unused]] BSScript::IVirtualMachine* a_vm, char* buffer, size_t bufferSize, bool unk, bool unk2)
	{
		return CALL(REL::VariantID(97507, 104295, 0x126eec0).offset(), void, const RE::BSScript::Variable&, char*, uint32_t, bool, bool)(a_variable, buffer, bufferSize, unk, unk2);


		util::report_and_fail("FormatVariableValueName is not implemented for this type of variable");
		// TODO: Finish
		/*using namespace RE;
		using namespace RE::BSScript;
		auto type = a_variable.GetType().GetUnmangledRawType();

		BSFixedString stringResult;
		switch (type) {
		case TypeInfo::RawType::kNone:
		{
			stringResult = "None";
			return a_result;
			break;
		}
		case TypeInfo::RawType::kObject:
		{
			if (sourceVar.GetObject() == nullptr) {
				stringResult = "None";
			} else {
				auto typeName = sourceVar.GetType().GetTypeInfo()->name;
				BSFixedString handleName;
				// NOTE: Skyrim actually directly calls `SkyrimScript::HandlePolicy` singleton, but we shortcut here to avoid
				// directly calling back into Skyrim code, plus allows flexibility should handle policy change
				vm->GetObjectHandlePolicy()->ConvertHandleToString(sourceVar.GetObject()->GetHandle(), handleName);

				stringResult = std::format("[{} <{}>]", typeName.c_str(), handleName.c_str());
			}
			break;
		}
		case TypeInfo::RawType::kInt:
		{
			stringResult = std::to_string(sourceVar.GetSInt());
		}
		case TypeInfo::RawType::kFloat:
		{
			stringResult = std::to_string(sourceVar.GetFloat());
		}
		case TypeInfo::RawType::kBool:
		{
			if (sourceVar.GetBool()) {
				stringResult = "True";
			} else {
				stringResult = "False";
			}
		}
		case TypeInfo::RawType::kObjectArray:
		case TypeInfo::RawType::kStringArray:
		case TypeInfo::RawType::kIntArray:
		case TypeInfo::RawType::kFloatArray:
		case TypeInfo::RawType::kBoolArray:
		{

		}
		default:
		{
			// TODO: Unfinished
		}
		}
		// TODO:

		// String has no cast errors, return in all cases
		a_result.SetString(stringResult);
		return a_result;
		break;*/
	}
}