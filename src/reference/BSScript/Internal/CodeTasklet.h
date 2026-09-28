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

		// override (IFuncCallQuery)
		STUB_VFUNC(0x12787A0, bool, CodeTasklet, GetFunctionCallInfo, CallType&, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&, BSFixedString&, RE::BSScript::Variable&, BSScrapArray<RE::BSScript::Variable>&)

		void Process();

		void SetupFromStack(BSBitReader& reader);

		bool ConvertArgumentToVariable(ByteCode::Argument& argument, RE::BSScript::Variable& outVariable);

		void HandleIADD(BSBitReader& reader);
		void HandleFADD(BSBitReader& reader);
		void HandleISUB(BSBitReader& reader);
		void HandleFSUB(BSBitReader& reader);
		void HandleIMUL(BSBitReader& reader);
		void HandleFMUL(BSBitReader& reader);
		void HandleIDIV(BSBitReader& reader);
		void HandleFDIV(BSBitReader& reader);
		void HandleIMOD(BSBitReader& reader);

		// Members
		RE::BSScript::Stack*                                    stack;                    // 10
		VirtualMachine*                           vm;                       // 18
		RE::BSScript::ErrorLogger*                              errorLogger;              // 20
		REX::EnumSet<ResumeReason, std::uint32_t> resumeReason;             // 28
		std::uint32_t                             pad2C;                    // 2C
		RE::BSScript::StackFrame*                 topFrame;                 // 30
		std::uint32_t                             frameMemoryPage;          // 38
		std::int8_t                               jumpBitCount;             // 3C
		std::int8_t                               localVarBitCount;         // 3D
		std::int8_t                               memberVarBitCount;        // 3E
		std::uint8_t                              pad3F;                    // 3F
		std::uint32_t                             instructionDataBitCount;  // 40
		std::uint32_t                             pad44;                    // 44
		const void*                               instructionDataStart;     // 48
	};

	static_assert(sizeof(CodeTasklet) == sizeof(RE::BSScript::Internal::CodeTasklet));
}