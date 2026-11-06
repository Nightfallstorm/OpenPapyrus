#pragma once
#include "RE/E/ErrorLogger.h"

// Helper logic for common Skyrim patterns

namespace Source::BSScript
{
	class IVirtualMachine;
	constexpr auto FLOAT_MINIMUM = 0.0001f;

	__attribute__((format(printf, 4, 5)))
	void FormatAndPostError(RE::BSScript::ErrorLogger* a_logger, const RE::BSTSmartPointer<RE::BSScript::Stack>& a_stack, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...);

	__attribute__((format(printf, 4, 5)))
	void FormatAndPostError(RE::BSScript::ErrorLogger* a_logger, RE::BSScript::Stack* a_stack, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...);

	void FormatAndPostErrorNoStack(RE::BSScript::ErrorLogger* a_logger, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...);

	bool FormatVariableTypeName(const RE::BSScript::Variable& a_variable, RE::BSFixedString& a_outTypeName);

	bool FormatTypeName(const RE::BSScript::TypeInfo& a_type, RE::BSFixedString& a_outTypeName);

	/* 0x1236A10
	 * This differs from Vanilla Skyrim in the following ways:
	 * - VM passed as additional arg (Vanilla Skyrim invokes hardcoded SkyrimScript::HandlePolicy singleton directly, we route through VM for flexibility)
	 */
	void FormatVariableValueName(const RE::BSScript::Variable& a_variable, char* buffer, size_t bufferSize, bool a_quoteStrings, bool a_omitObjectType);


	// TODO: Should be in Stack, not here
	// Stack::sub_141244A90 - one line per frame, innermost first
	void BuildStackTrace(RE::BSScript::Stack* a_stack, RE::BSScrapArray<RE::BSFixedString>& a_lines);

	// Stack::DumpDebugInfo (ID 97754) - a_query is the RAW query pointer, not a smart pointer
	void DumpStackDebugInfo(RE::BSScript::Stack* a_stack, RE::BSScript::Internal::IFuncCallQuery* a_query, RE::BSScript::ErrorLogger* a_logger);

	// Stack::DumpBaseDebugInfo (0x12469E0)
	void DumpBaseStackDebugInfo(RE::BSScript::Stack* a_stack, RE::BSScript::ErrorLogger* a_logger);

	// Stack::PrintStackTrace (ID 97753)
	void PrintStackTrace(RE::BSScript::Stack* a_stack, RE::BSScript::ErrorLogger* a_logger);
}