#pragma once

#include "RE/I/IFuncCallQuery.h"

namespace Engine::BSScript::Internal
{
	class VirtualMachine;
	using namespace RE;

	using BSBitReader = RE::BSScript::BSBitReader;
	using Argument = RE::BSScript::ByteCode::Argument;

	struct CpuInterval;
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

		bool GetFunctionCallInfo(CallType& a_callType, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_objType, BSFixedString& a_name, RE::BSScript::Variable& a_obj, BSScrapArray<RE::BSScript::Variable>& a_arg) const override;

		void Process();

		bool ReturnValueAndResumeCaller(const RE::BSScript::Variable& returnValue, BSBitReader& reader, CpuInterval& cpu);

		void CompleteFunctionCall(BSBitReader& reader);

		void HandleIADD(BSBitReader& reader) const;

		void HandleFADD(BSBitReader& reader) const;

		void HandleISUB(BSBitReader& reader) const;

		void HandleFSUB(BSBitReader& reader) const;

		void HandleIMUL(BSBitReader& reader) const;

		void HandleFMUL(BSBitReader& reader) const;

		void HandleIDIV(BSBitReader& reader) const;

		void HandleFDIV(BSBitReader& reader) const;

		void HandleIMOD(BSBitReader& reader) const;

		void HandleNOT(BSBitReader& reader) const;

		void HandleINEG(BSBitReader& reader) const;

		void HandleFNEG(BSBitReader& reader) const;

		void HandleASSIGN(BSBitReader& reader) const;

		void HandleCAST(BSBitReader& reader) const;

		void HandleCMP_EQ(BSBitReader& reader) const;

		void HandleCMP_LT(BSBitReader& reader) const;

		void HandleCMP_LTE(BSBitReader& reader) const;

		void HandleCMP_GT(BSBitReader& reader) const;

		void HandleCMP_GTE(BSBitReader& reader) const;

		void HandleJMP(BSBitReader& reader) const;

		void HandleJMPIfTrue(BSBitReader& reader) const;

		void HandleJMPIfFalse(BSBitReader& reader) const;

		bool HandleCALL(BSBitReader& reader, CpuInterval& cpu);

		bool HandleRETURN(BSBitReader& reader, CpuInterval& cpu);

		void HandleSTRCAT(BSBitReader& reader) const;

		void HandleARRAY_CREATE(BSBitReader& reader) const;

		void HandleARRAY_LENGTH(BSBitReader& reader) const;

		void HandleARRAY_GETELEMENT(BSBitReader& reader) const;

		void HandleARRAY_SETELEMENT(BSBitReader& reader) const;

		void HandleARRAY_FINDELEMENT(BSBitReader& reader, bool reverseFind) const;

		// TODO: Improve name when fully reversed
		bool StoreVariable(const Argument& a_argIdentifier, const RE::BSScript::Variable& a_variable, bool allowTypeMismatchAsWarning, bool isArrayIndexed, std::int32_t arrayIndex, bool* voidSlot = nullptr) const;

		void CastAndStoreVariable(const Argument& a_argIdentifier, const RE::BSScript::Variable& a_variable) const;

		RE::BSScript::Variable& ConvertVariable(RE::BSScript::Variable& a_result, const RE::BSScript::Variable& varWithTargetType, const RE::BSScript::Variable& sourceVar) const;

		bool ConvertArgumentToVariable(const Argument& argument, RE::BSScript::Variable& outVariable) const;

		bool GetVarForArgument(const Argument& argument, bool& isSelf, bool& isStateTBD, RE::BSScript::Variable*& outVariable) const;

		bool GetVarFromArray(const RE::BSScript::Variable& arrayVariable, int32_t arrayIndex, RE::BSScript::Variable*& outVariable) const;

		void SetupFromStack(BSBitReader& reader);

		// Members
		RE::BSScript::Stack*                      stack;                     // 10 - Must be non-owning to prevent CodeTasklet and Stack holding each other alive
		VirtualMachine*                           vm;                        // 18
		RE::BSScript::ErrorLogger*                errorLogger;               // 20
		REX::EnumSet<ResumeReason, std::uint32_t> resumeReason;              // 28
		[[maybe_unused]] std::uint32_t            pad2C{};                     // 2C
		RE::BSScript::StackFrame*                 topFrame{ nullptr };       // 30
		std::uint32_t                             frameMemoryPage{};         // 38
		std::int8_t                               jumpBitCount{};            // 3C
		std::int8_t                               localVarBitCount{};        // 3D
		std::int8_t                               memberVarBitCount{};       // 3E
		bool                                      callFailed{};                // 3F - DIVERGENCE: local to this tasklet
		std::uint32_t                             instructionDataBitCount{}; // 40
		[[maybe_unused]] std::uint32_t            pad44{};                     // 44
		const void*                               instructionDataStart{};    // 48
	};

	static_assert(sizeof(CodeTasklet) == sizeof(RE::BSScript::Internal::CodeTasklet));
}