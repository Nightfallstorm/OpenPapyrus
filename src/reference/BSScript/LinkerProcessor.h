#pragma once
#include "IObjectProcessor.h"
#include "IVirtualMachine.h"
#include "Internal/LinkedType.h"

namespace Source::BSScript
{
	using namespace RE;
	using namespace RE::BSScript;

	class LinkerProcessor : public IObjectProcessor
	{
	public:
		~LinkerProcessor() override;

		LinkerProcessor(RE::BSScript::ErrorLogger* a_errorLogger, BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >* a_objectMap);

		// override (IObjectProcessor)
		IObjectProcessor* Clone() override;

		void SetLoader(RE::BSScript::ILoader* a_loader) override;
		bool Process(const BSFixedString& a_className) override;

		bool ConvertVariableType(const BSFixedString& a_typeName, TypeInfo& a_outType);

		// members
		IVirtualMachine* vm;                                                   // 08
		RE::BSScript::ErrorLogger* errorHandler;                                             // 10
		RE::BSScript::ILoader* loader;                                                       // 18
		bool allowRelinking;                                                                 // 20 - whether to allow relinking when calling `Process` on already linked class
		BSScrapArray<BSFixedString> loadedParents;                                           // 28
		BSScrapArray<BSFixedString> objectsToTypecheck;                                      // 48
		BSScrapArray<BSFixedString> processQueue;                                            // 68
		BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >* classMap; // 88

		TES_HEAP_REDEFINE_NEW()
	private:
		// TODO: Sort by address to keep properly organized
		void LoadAndLinkClass(BSFixedString& a_className, bool relink);
		bool LinkParentClass(Internal::LinkedType& a_linkedType, BSFixedString& a_parentClassName);
		bool ConvertObjectVariables(RE::BSScript::UnlinkedTypes::Object& a_unlinkedObject, Internal::LinkedType& a_linkedType);

		bool ConvertStaticFunction(UnlinkedTypes::Object& a_unlinkedObject, Internal::LinkedType& a_linkedType);
		bool ConvertState(UnlinkedTypes::Object& a_unlinkedObject, const BSFixedString& a_stateName, Internal::LinkedType& a_linkedType);

		// TODO: Supposed to be part of `UnlinkedTypes::Function`
		static bool ConvertFunction(UnlinkedTypes::Function* a_this, UnlinkedTypes::Object& a_obj, const BSFixedString& a_typeName, const BSFixedString& a_stateName, const BSFixedString& a_fnName, BSTScrapHashMap<BSFixedString, uint32_t>* a_variableSlotMap, UnlinkedTypes::ConvertTypeFunctor* a_functor, BSScrapArray<std::uint16_t>* a_debugLines, ErrorLogger* a_logger, BSTSmartPointer<IFunction>& a_convertedFunction);
		
		// TODO: Supposed to be part of `ObjectTypeInfo`
		static void CopyFromLinkedType(BSTSmartPointer<ObjectTypeInfo>& a_this, Internal::LinkedType& a_linkedType, ErrorLogger* a_errorLogger);

	};

	static_assert(sizeof(LinkerProcessor) == 0x90);
}