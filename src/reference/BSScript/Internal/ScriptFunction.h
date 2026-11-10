#pragma once

namespace Source::BSScript::Internal
{
	class VirtualMachine;
	using namespace RE;
	using namespace BSScript;
	using namespace Internal;

	struct ScriptFunctionData
	{
		ScriptFunctionData() :
			descTable(0, 0), isStatic(false), padding(0), functionType(), flags(0) {}

		BSFixedString                                   name;
		BSFixedString                                   typeName;
		BSFixedString                                   stateName;
		RE::BSScript::TypeInfo                          retType;
		RE::BSScript::Internal::VDescTable              descTable;
		bool                                            isStatic;
		uint16_t                                        padding;
		RE::BSScript::IFunction::FunctionType           functionType;
		uint32_t                                        flags;
		BSFixedString                                   docString;
		RE::BSScript::ByteCode::PackedInstructionStream instructionStream;
		BSFixedString                                   sourceFileName;
		BSScrapArray<uint16_t>                          debugLines;
	};

	class ScriptFunction : public RE::BSScript::IFunction
	{
	public:
		explicit ScriptFunction(ScriptFunctionData& data);

		~ScriptFunction() override = default; // 00

		// override (IFunction)
		const BSFixedString&   GetName() const override;                                                                                                                                                          // 01 - { return functionName; }
		const BSFixedString&   GetObjectTypeName() const override;                                                                                                                                                // 02 - { return scriptName; }
		const BSFixedString&   GetStateName() const override;                                                                                                                                                     // 03 - { return stateName; }
		RE::BSScript::TypeInfo GetReturnType() const override;                                                                                                                                                    // 04 - { return returnType; }
		std::uint32_t          GetParamCount() const override;                                                                                                                                                    // 05 - { return varInfo.numParams; }
		void                   GetParam(std::uint32_t a_idx, BSFixedString& a_nameOut, RE::BSScript::TypeInfo& a_typeOut) const override;                                                                         // 06
		std::uint32_t          GetStackFrameSize() const override;                                                                                                                                                // 07 - { return (descTable.totalEntries - descTable.paramCount) + GetNumParams(); }
		bool                   GetIsNative() const override;                                                                                                                                                      // 08 - { return false; }
		bool                   GetIsStatic() const override;                                                                                                                                                      // 09 - { return isStatic; }
		bool                   GetIsEmpty() const override;                                                                                                                                                       // 0A - { return instructions.numInstructionBits == 0; }
		FunctionType           GetFunctionType() const override;                                                                                                                                                  // 0B - { return functionType; }
		std::uint32_t          GetUserFlags() const override;                                                                                                                                                     // 0C - { return userFlags; }
		const BSFixedString&   GetDocString() const override;                                                                                                                                                     // 0D - { return docString; }
		void                   InsertLocals(RE::BSScript::StackFrame* a_frame) override;                                                                                                                          // 0E
		CallResult             Call(const BSTSmartPointer<RE::BSScript::Stack>& a_stack, RE::BSScript::ErrorLogger* a_logger, RE::BSScript::Internal::VirtualMachine* a_vm, bool a_callingFromTasklets) override; // 0F
		const BSFixedString&   GetSourceFilename() const override;                                                                                                                                                // 10 - { return sourceFileName; }
		bool                   TranslateIPToLineNumber(std::uint32_t a_indexPtr, std::uint32_t& a_lineNumberOut) const override;                                                                                  // 11
		bool                   GetVarNameForStackIndex(std::uint32_t a_idx, BSFixedString& a_nameOut) const override;                                                                                             // 12
		bool                   CanBeCalledFromTasklets() const override;                                                                                                                                          // 13 - { return true; }
		void                   SetCallableFromTasklets(bool a_callable) override;                                                                                                                                 // 14 - { return; }

		// members
		BSFixedString                                   name;            // 10
		BSFixedString                                   objName;         // 18
		BSFixedString                                   stateName;       // 20
		RE::BSScript::TypeInfo                          retType;         // 28
		RE::BSScript::Internal::VDescTable              descTable;       // 30
		std::uint32_t                                   userFlags;       // 40
		std::uint32_t                                   pad44;           // 44
		RE::BSScript::ByteCode::PackedInstructionStream instructions;    // 48
		REX::EnumSet<FunctionType, std::uint16_t>       functionType;    // 58
		bool                                            isStatic;        // 5A
		std::uint8_t                                    pad5B;           // 5B
		std::uint32_t                                   pad5C;           // 5C
		BSFixedString                                   docString;       // 60
		BSFixedString                                   sourceFileName;  // 68
		std::uint32_t                                   lineNumberCount; // 70
		std::uint32_t                                   pad74;           // 74
		std::uint16_t*                                  lineNumbers;     // 78
	};

	static_assert(sizeof(ScriptFunction) == 0x80);
}