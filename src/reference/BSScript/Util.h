#pragma once
#include "RE/E/ErrorLogger.h"

// Helper logic for common Skyrim patterns

namespace Source::BSScript
{
	class IVirtualMachine;
	constexpr auto FLOAT_MINIMUM = 0.0001f;
	void FormatAndPostError(RE::BSScript::ErrorLogger* a_logger, const RE::BSTSmartPointer<RE::BSScript::Stack>& a_stack, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...);
	void FormatAndPostErrorNoStack(RE::BSScript::ErrorLogger* a_logger, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...);
	bool FormatVariableTypeName(const RE::BSScript::Variable& a_variable, RE::BSFixedString& a_outTypeName);
	bool FormatTypeName(const RE::BSScript::TypeInfo& a_type, RE::BSFixedString& a_outTypeName);
	/* 0x1236A10
	 * This differs from Vanilla Skyrim in the following ways:
	 * - VM passed as additional arg (Vanilla Skyrim invokes hardcoded SkyrimScript::HandlePolicy singleton directly, we route through VM for flexibility)
	 */
	void FormatVariableValueName(const RE::BSScript::Variable& a_variable, IVirtualMachine* a_vm, char* buffer, size_t bufferSize, bool unk, bool unk2);

}