#pragma once

#include "BSBitReader.h"
#include "RE/I/IFuncCallQuery.h"
#include "reference/Stub.h"
#include "reference/BSScript/ByteCode/Argument.h"


namespace Source::BSScript::Internal
{
	class VirtualMachine;
	using namespace RE;

	class CodeTasklet : public RE::BSScript::Internal::IFuncCallQuery
	{
	public:
		enum class ResumeReason
		{
			kNotResuming = 0,
			kNotResumingNoIncrement = 1,
			kInitialStart = 2,
			kFunctionReturn = 3,
			kRetryInstruction = 4,
			kFunctionCall = 5
		};

		enum class OpCode
		{
			kNOP,
			kIADD,
			kFADD,
			kISUB,
			kFSUB,
			kIMUL,
			kFMUL,
			kIDIV,
			kFDIV,
			kIMOD,
			kNOT,
			kINEG,
			kFNEG,
			kASSIGN,
			kCAST,
			kCMP_EQ,
			kCMP_LT,
			kCMP_LTE,
			kCMP_GT,
			kCMP_GTE,
			kJMP,
			kJMPT,
			kJMPF,
			kCALLMETHOD,
			kCALLPARENT,
			kCALLSTATIC,
			kRETURN,
			kSTRCAT,
			kPROPGET,
			kPROPSET,
			kARRAY_CREATE,
			kARRAY_LENGTH,
			kARRAY_GETELEMENT,
			kARRAY_SETELEMENT,
			kARRAY_FINDELEMENT,
			kARRAY_RFINDELEMENT
		};

		explicit CodeTasklet(RE::BSScript::Stack* a_stack, VirtualMachine* a_vm, RE::BSScript::ErrorLogger* a_errorLogger);

		~CodeTasklet() override = default;

		// override (IFuncCallQuery)
		STUB_VFUNC(REL::VariantID(98523, 105179, 0x12b1a10).offset(), bool, CodeTasklet, GetFunctionCallInfo, CallType&, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&, BSFixedString&, RE::BSScript::Variable&, BSScrapArray<RE::BSScript::Variable>&)

		void Process();

		void SetupFromStack(BSBitReader& reader);

		bool ConvertArgumentToVariable(const ByteCode::Argument& argument, RE::BSScript::Variable& outVariable) const;

		static std::int32_t CompareVariables(const RE::BSScript::Variable& left, const RE::BSScript::Variable& right);
		bool GetVarForArgument(const ByteCode::Argument& argument, bool& isSelf, bool& isStateTBD, RE::BSScript::Variable*& outVariable) const;
		bool GetVarFromArray(const RE::BSScript::Variable& arrayVariable, int32_t arrayIndex, RE::BSScript::Variable*& outVariable) const;

		// TODO: Improve name when fully reversed
		void StoreVariable(ByteCode::Argument& a_argIdentifier, RE::BSScript::Variable& a_variable, bool allowTypeMismatchAsWarning, bool isArrayIndexed, std::int32_t arrayIndex) const;
		void CastAndStoreVariable(const ByteCode::Argument& a_argIdentifier, RE::BSScript::Variable& a_variable);
		RE::BSScript::Variable& ConvertVariable(RE::BSScript::Variable& a_result, const RE::BSScript::Variable& varWithTargetType, const RE::BSScript::Variable& sourceVar);
		void CompleteFunctionCall(BSBitReader& reader) const;
		bool ReturnValueAndResumeCaller(const RE::BSScript::Variable& returnValue, BSBitReader& reader);
		bool VariableIsTruthy(const RE::BSScript::Variable& variable);

		void HandleIADD(BSBitReader& reader);
		void HandleFADD(BSBitReader& reader);
		void HandleISUB(BSBitReader& reader);
		void HandleFSUB(BSBitReader& reader);
		void HandleIMUL(BSBitReader& reader);
		void HandleFMUL(BSBitReader& reader);
		void HandleIDIV(BSBitReader& reader);
		void HandleFDIV(BSBitReader& reader);
		void HandleIMOD(BSBitReader& reader);
		void HandleNOT(BSBitReader& reader);
		void HandleINEG(BSBitReader& reader);
		void HandleFNEG(BSBitReader& reader);
		void HandleASSIGN(BSBitReader& reader);
		void HandleCAST(BSBitReader& reader);
		void HandleCMP_EQ(BSBitReader& reader);
		void HandleCMP_LT(BSBitReader& reader);
		void HandleCMP_LTE(BSBitReader& reader);
		void HandleCMP_GT(BSBitReader& reader);
		void HandleCMP_GTE(BSBitReader& reader);
		void HandleJMP(BSBitReader& reader) const;
		void HandleJMPIfTrue(BSBitReader& reader);
		void HandleJMPIfFalse(BSBitReader& reader);
		bool HandleCALL(BSBitReader& reader);
		bool HandleRETURN(BSBitReader& reader);
		void HandleSTRCAT(BSBitReader& reader);
		void HandleARRAY_CREATE(BSBitReader& reader);
		void HandleARRAY_LENGTH(BSBitReader& reader);
		void HandleARRAY_GETELEMENT(BSBitReader& reader);
		void HandleARRAY_SETELEMENT(BSBitReader& reader);
		void HandleARRAY_FINDELEMENT(BSBitReader& reader, bool reverseFind) const;

		// Members
		BSTSmartPointer<RE::BSScript::Stack>      stack;                    // 10
		VirtualMachine*                           vm;                       // 18
		RE::BSScript::ErrorLogger*                errorLogger;              // 20
		REX::EnumSet<ResumeReason, std::uint32_t> resumeReason;             // 28
		std::uint32_t                             pad2C;                    // 2C
		RE::BSScript::StackFrame*                 topFrame { nullptr };     // 30
		std::uint32_t                             frameMemoryPage {};       // 38
		std::int8_t                               jumpBitCount {};             // 3C
		std::int8_t                               localVarBitCount {};         // 3D
		std::int8_t                               memberVarBitCount {};        // 3E
		std::uint8_t                              pad3F;                    // 3F
		std::uint32_t                             instructionDataBitCount {};  // 40
		std::uint32_t                             pad44;                    // 44
		const void*                               instructionDataStart {};     // 48
	};

	static_assert(sizeof(CodeTasklet) == sizeof(RE::BSScript::Internal::CodeTasklet));
}