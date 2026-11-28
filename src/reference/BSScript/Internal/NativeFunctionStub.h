#pragma once

#include "RE/B/BSFixedString.h"
#include "RE/B/BSTSmartPointer.h"

// TODO: Consider if this should be in CLIB

namespace Source::BSScript::Internal
{
	using namespace RE;
	using namespace RE::BSScript;

	struct NativeFunctionStubData
	{
		BSFixedString                      name;
		BSFixedString                      typeName;
		BSFixedString                      stateName;
		TypeInfo                           retType;
		RE::BSScript::Internal::VDescTable descTable{ 0, 0 };
		bool                               isGlobal;
		uint32_t                           userFlags;
		BSFixedString                      docString;
	};

	class NativeFunctionStub : public IFunction
	{
	public:
		explicit NativeFunctionStub(NativeFunctionStubData& data);

		~NativeFunctionStub() override; // 00

		// add
		const BSFixedString& GetName() const override;                                                                                                                              // 01
		const BSFixedString& GetObjectTypeName() const override;                                                                                                                    // 02
		const BSFixedString& GetStateName() const override;                                                                                                                         // 03
		TypeInfo             GetReturnType() const override;                                                                                                                        // 04
		std::uint32_t        GetParamCount() const override;                                                                                                                        // 05
		void                 GetParam(std::uint32_t a_idx, BSFixedString& a_nameOut, TypeInfo& a_typeOut) const override;                                                           // 06
		std::uint32_t        GetStackFrameSize() const override;                                                                                                                    // 07
		bool                 GetIsNative() const override;                                                                                                                          // 08
		bool                 GetIsStatic() const override;                                                                                                                          // 09
		bool                 GetIsEmpty() const override;                                                                                                                           // 0A
		FunctionType         GetFunctionType() const override;                                                                                                                      // 0B
		std::uint32_t        GetUserFlags() const override;                                                                                                                         // 0C
		const BSFixedString& GetDocString() const override;                                                                                                                         // 0D
		void                 InsertLocals(StackFrame* a_frame) override;                                                                                                            // 0E
		CallResult           Call(const BSTSmartPointer<Stack>& a_stack, ErrorLogger* a_logger, RE::BSScript::Internal::VirtualMachine* a_vm, bool a_callingFromTasklets) override; // 0F
		const BSFixedString& GetSourceFilename() const override;                                                                                                                    // 10
		bool                 TranslateIPToLineNumber(std::uint32_t a_indexPtr, std::uint32_t& a_lineNumberOut) const override;                                                      // 11
		bool                 GetVarNameForStackIndex(std::uint32_t a_idx, BSFixedString& a_nameOut) const override;                                                                 // 12
		bool                 CanBeCalledFromTasklets() const override;                                                                                                              // 13
		void                 SetCallableFromTasklets(bool a_callable) override;                                                                                                     // 14

		// members
		BSFixedString                      name;
		BSFixedString                      typeName;
		BSFixedString                      stateName;
		TypeInfo                           retType;
		RE::BSScript::Internal::VDescTable descTable;
		bool                               isGlobal;
		bool                               isCallableFromTasklets;
		bool                               isLatent{ false };  // 42 - same byte as NativeFunctionBase::_isLatent, so a cast to NativeFunctionBase reads false for stubs (was uninitialized padding)
		std::uint8_t                       pad43{ 0 };         // 43
		uint32_t                           userFlags;
		BSFixedString                      docString;
	};

	static_assert(sizeof(NativeFunctionStub) == 0x50);
}