#pragma once
#include "IObjectProcessor.h"
#include "IVirtualMachine.h"

namespace Engine::BSScript
{
	class LinkingObject;
	using namespace RE;
	using namespace RE::BSScript;

	struct NameIndexTable
	{
		static constexpr std::uint32_t kEmptySlot = 0x1FFFF;

		std::uint32_t* slots;    // 00 - scrap-heap allocated, capacity entries
		std::uint32_t  capacity; // 08 - power of two, or 0 when the source is empty
		// 0C - never written here (likely pad, struct probably 0x10)
	};

	static_assert(sizeof(NameIndexTable) == 0x10);

	class LinkerProcessor : public IObjectProcessor
	{
	public:
		class LinkingObject
		{
		public:
			bool                                                                                             valid;
			BSFixedString                                                                                    className;
			BSTSmartPointer<ObjectTypeInfo>                                                                  parentTypeInfo;
			std::uint32_t                                                                                    userFlags;
			std::unordered_map<BSFixedString, std::uint8_t>                                                  userFlagMap;
			BSFixedString                                                                                    docString;
			std::unordered_map<BSFixedString, TypeInfo>                                                      variableMap;
			std::unordered_map<BSFixedString, std::uint32_t>                                                 variableUserFlagMap;
			std::unordered_map<BSFixedString, std::uint32_t>                                                 variableIndexMap;
			std::unordered_map<BSFixedString, PropertyTypeInfo>                                              propertyMap;
			std::unordered_map<BSFixedString, BSTSmartPointer<IFunction>>                                    staticFuncMap;
			std::unordered_map<BSFixedString, BSTSmartPointer<IFunction>>                                    memberFuncMap;
			std::unordered_map<BSFixedString, std::unordered_map<BSFixedString, BSTSmartPointer<IFunction>>> stateMap;
			BSFixedString                                                                                    autoStateName;
			std::unordered_map<BSFixedString, Variable>                                                      initialValueMap;
		};

		~LinkerProcessor() override;

		LinkerProcessor(RE::BSScript::ErrorLogger* a_errorLogger, BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >* a_objectMap);

		// override (IObjectProcessor)
		IObjectProcessor* Clone() override;

		void SetLoader(RE::BSScript::ILoader* a_loader) override;

		bool Process(const BSFixedString& a_className) override;

		bool ConvertVariableType(const BSFixedString& a_typeName, TypeInfo& a_outType);

		// members
		IVirtualMachine*                                             vm;                 // 08
		ErrorLogger*                                                 errorHandler;       // 10
		ILoader*                                                     loader;             // 18
		bool                                                         allowRelinking;     // 20 - whether to allow relinking when calling `Process` on already linked class
		BSScrapArray<BSFixedString>                                  loadedParents;      // 28
		BSScrapArray<BSFixedString>                                  objectsToTypecheck; // 48
		BSScrapArray<BSFixedString>                                  processQueue;       // 68
		BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >* classMap;           // 88

		TES_HEAP_REDEFINE_NEW()

		// TODO: Supposed to be part of `UnlinkedTypes::Function`
		static bool ConvertFunction(UnlinkedTypes::Function* a_this, const BSFixedString& a_fileName, const BSFixedString& a_typeName, const BSFixedString& a_stateName, const BSFixedString& a_fnName, std::unordered_map<BSFixedString, uint32_t>* a_variableSlotMap, UnlinkedTypes::ConvertTypeFunctor* a_functor, BSScrapArray<std::uint32_t>* a_debugLines, ErrorLogger* a_logger, BSTSmartPointer<IFunction>& a_convertedFunction);

		// TODO: Supposed to be part of `ObjectTypeInfo` (sub_1412380e0)
		static void PopulateVariableSlotMap(BSTSmartPointer<ObjectTypeInfo>& a_this, std::unordered_map<BSFixedString, std::uint32_t>& a_slotMap, bool a_includeInherited);

	private:
		// TODO: Sort by address to keep properly organized
		void LoadAndLinkClass(BSFixedString& a_className, bool relink);

		bool LinkParentClass(LinkingObject& a_linkedType, BSFixedString& a_parentClassName);

		bool ConvertObjectVariables(UnlinkedTypes::Object& a_unlinkedObject, LinkingObject& a_linkedType);

		bool ConvertStaticFunction(UnlinkedTypes::Object& a_unlinkedObject, LinkingObject& a_linkedType);

		bool ConvertState(UnlinkedTypes::Object& a_unlinkedObject, const BSFixedString& a_stateName, LinkingObject& a_linkedType);

		// TODO: Should be part of InstructionStream
		static void ResolveVariableReferences(UnlinkedTypes::InstructionStream& a_this, const RE::BSScript::Internal::VDescTable& a_descTable, const NameIndexTable& a_indexTable, std::unordered_map<BSFixedString, std::uint32_t>* a_variableSlotMap, ErrorLogger* a_logger, const BSFixedString& a_typeName, const BSFixedString& a_fnName);

		void AddConvertedFunction(BSTSmartPointer<IFunction>& a_function, LinkingObject& a_linkedType) const;

		bool ConvertProperties(UnlinkedTypes::Object& a_unlinkedObject, LinkingObject& a_linkedType);

		void ProcessDeferredTypeChecks() const;
	};

	static_assert(sizeof(LinkerProcessor) == 0x90);
}