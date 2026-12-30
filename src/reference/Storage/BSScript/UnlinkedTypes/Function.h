#pragma once

#include "../../Storage.h"

namespace Source::Storage::BSScript::UnlinkedTypes
{
	class Function : public RE::BSScript::UnlinkedTypes::Function
	{
	public:
		// Builds the description of a frame's function (decompiles its instructions) into `a_out`. False when the function's object type is not among the
		// frame's type and its ancestors
		static bool Get(RE::BSTSmartPointer<RE::BSScript::IFunction>* a_function, RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>* a_frameType, RE::BSScript::ErrorLogger* a_logger,
			RE::BSScript::UnlinkedTypes::Function* a_out);

		// Registers every string the description carries: its return type and doc string, its parameters and locals (names and types)
		// and the identifiers and strings its instructions use
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable) const;

		// Writes the description: return type, doc string, flags, parameters, locals and instructions
		bool Write(const SaveContext& a_context) const;

		// Reads a description written by `Write` into this function: return type, flags, parameters, locals and instructions (the doc string is read or skipped).
		// `a_relPath` names the file in the messages
		[[nodiscard]] bool Read(const LoadContext& a_context, bool a_readDocString, const char* a_relPath);

	private:
		// Fills `a_out` from a loaded function: its header, parameters, locals and the decompiled instruction stream
		static void Build(RE::BSScript::UnlinkedTypes::Function& a_out, RE::BSTSmartPointer<RE::BSScript::IFunction>* a_function,
			const RE::BSScrapArray<RE::BSFixedString>* a_memberVariableNames, RE::BSScript::ErrorLogger* a_logger);
	};
	static_assert(sizeof(Function) == sizeof(RE::BSScript::UnlinkedTypes::Function));
}
