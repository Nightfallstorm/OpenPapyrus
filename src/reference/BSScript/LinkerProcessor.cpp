#include "LinkerProcessor.h"

#include "ObjectTypeInfo.h"
#include "Internal/LinkedType.h"
#include "reference/Stub.h"
#include "reference/TLSTaskFlagGuard.h"

namespace Source::BSScript
{
	LinkerProcessor::~LinkerProcessor()
	{
		STUB_PENDING_RE()
	}

	LinkerProcessor::LinkerProcessor(RE::BSScript::ErrorLogger* a_errorLogger, BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >* a_objectMap) :
		vm(nullptr), errorHandler(a_errorLogger), loader(nullptr), allowRelinking(false), classMap(a_objectMap)
	{
		loadedParents.clear();
		objectsToTypecheck.clear();
		processQueue.clear();
	}

	IObjectProcessor* LinkerProcessor::Clone()
	{
		TRACK_CALL();
		const auto originalFlag = GetStaticTLSData()->taskFlag;
		GetStaticTLSData()->taskFlag = 0x14;
		const auto newLinkerProcessor = new LinkerProcessor(errorHandler, classMap);
		GetStaticTLSData()->taskFlag = originalFlag;
		return newLinkerProcessor;
	}

	void LinkerProcessor::SetLoader(RE::BSScript::ILoader* a_loader) { loader = a_loader; }

	bool LinkerProcessor::Process(const BSFixedString& a_className)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::TaskFlag::unk17);
		if (!loader) {
			char message[0x400];
			std::snprintf(message, sizeof(message), "Error: Cannot link class \"%s\" without a loader", a_className.c_str());

			errorHandler->PostErrorImpl(message, RE::BSScript::ErrorLogger::Severity::kFatal);
			return false;
		}

		// Clear all temporary processing objects first
		loadedParents.reserve(0x10);
		objectsToTypecheck.clear();
		objectsToTypecheck.reserve(0x80);
		processQueue.clear();
		processQueue.reserve(0x40);

		/* Push the initial classname for processing:
		* - Pop the class name
		* - Link the class (TODO: LoadedParents is cleared after each link, check how its used?)
		* - After linking, reloop through any new entries in the queue from Linking (TODO: Check exactly how this happens)
		* - When finish, process the `objectsToTypeCheck` (TODO: Check how its processed, suspected to be references in the original class)
		*/
		processQueue.push_back(a_className);
		bool first = true;
		while (!processQueue.empty()) {
			auto className = processQueue.back();
			processQueue.pop_back();

			loadedParents.clear();

			const auto shouldRelink = allowRelinking && first;
			LoadAndLinkClass(className, shouldRelink);
			first = false;
		}

		// Processes objectsToTypeCheck, likely this checks objects marked for checking by the original class?
		CALL(0x128ab50, void, LinkerProcessor*)(this);

		loadedParents.clear();
		objectsToTypecheck.clear();
		processQueue.clear();
		return true;
	}

	void LinkerProcessor::LoadAndLinkClass(BSFixedString& a_className, bool relink)
	{
		BSTSmartPointer<ObjectTypeInfo> objectTypeInfo = nullptr;

		// Pseudocode would basically be: auto objectTypeInfo = classMap.GetOrPut(key=a_className, default_value=new ObjectTypeInfo(a_className);
		if (const auto mapObject = classMap->find(a_className); mapObject == classMap->end() || mapObject->second == nullptr) {
			objectTypeInfo = BSTSmartPointer(new ObjectTypeInfo(a_className));
			classMap->emplace(a_className, objectTypeInfo);
		} else {
			objectTypeInfo = mapObject->second;
		}

		const auto linkStatus = objectTypeInfo->linkedValid;
		const auto shouldLink = linkStatus == RE::BSScript::ObjectTypeInfo::LinkValidState::kNotLinked ||
			(relink && linkStatus != BSScript::ObjectTypeInfo::LinkValidState::kCurrentlyLinking);
		if (shouldLink) {
			// ObjectTypeInfo::Clear(bool)
			CALL(0x12386d0, void, RE::BSScript::ObjectTypeInfo*, bool)(objectTypeInfo.get(), true);
			Internal::LinkedType linkedType {};
			linkedType.unk1 = 0;
			linkedType.className = a_className;
			linkedType.userFlags = 0;

			objectTypeInfo->linkedValid = ObjectTypeInfo::LinkValidState::kCurrentlyLinking;
			RE::BSScript::UnlinkedTypes::Object unlinkedObject{};
			// BSScript::UnlinkedTypes::Object constructor
			CALL(0x128CCE0, void, RE::BSScript::UnlinkedTypes::Object*)(&unlinkedObject);
			bool success = this->loader->GetClass(a_className.c_str(), unlinkedObject);
			if (!success) {
				linkedType.unk1 = 0;
			}
			else {
				linkedType.unk1 = 1;
				// BSScript::LinkerProcessor::LinkParentClass
				const bool linkParentSuccess = CALL(
					0x12885B0, bool, LinkerProcessor*, Internal::LinkedType*, BSFixedString&)(
						this, &linkedType, unlinkedObject.parentClassName);
				if (!linkParentSuccess) {
					linkedType.unk1 = 0;
				}
				linkedType.userFlags = unlinkedObject.userFlags;
				linkedType.docString = unlinkedObject.docString;
				linkedType.autoStateName = unlinkedObject.autoStateName;
				linkedType.userFlagMap.clear();
				for (const auto& [flag, data] : unlinkedObject.userFlagMap) {
					linkedType.userFlagMap.emplace(flag, data);
				}
				// BSScript::LinkerProcessor::ConvertObjectVariables
				bool linkObjectVarsSuccess = CALL(0x1288890, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, Internal::LinkedType*)(
					this, &unlinkedObject, &linkedType);
				if (!linkObjectVarsSuccess) {
					linkedType.unk1 = 0;
				}


				// Logic looks to be pre-emptive hashmap reservation, but requires private member access
				// Probably safe to keep commented out, at cost of some performance during link time
				// ReverseImpl_14128E90(linkedType.unk16, (unlinkedObject.properties.size() * 2 - unlinkedObject.memberFunctions.free))
				// BSScript::LinkerProcessor::ConvertProperties
				bool propertiesSuccess = CALL(0x12896E0, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, Internal::LinkedType*)(
					this, &unlinkedObject, &linkedType);
				if (!propertiesSuccess) {
					linkedType.unk1 = 0;
				}
				// BSScript::LinkerProcessor::ConvertStaticFunctions
				bool staticFunctionSuccess = CALL(0x1289EC0, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, Internal::LinkedType*)(
					this, &unlinkedObject, &linkedType);
				if (!staticFunctionSuccess) {
					linkedType.unk1 = 0;
				}

				// BSScript::LinkerProcessor::ConvertState <- using `sEmptyStateNameC_1431D0C58
				const auto emptyString = BSFixedString("");
				bool stateSuccess = CALL(0x128A250, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, BSFixedString, Internal::LinkedType*)(
					this, &unlinkedObject, emptyString, &linkedType);
				if (!stateSuccess) {
					linkedType.unk1 = 0;
				}
				/*
				*+0x37e                BSTHashMap::ReverseImpl_14128e2f0(this: &linkedType.unk17._pad_08,
				+0x37e                    unlinkedObject.stateMap._capacity - unlinkedObject.stateMap._free)
				*/

				for (const auto& [stateName, functionMap] : unlinkedObject.stateMap) {
					// BSScript::LinkerProcessor::ConvertState
					bool stateSuccess2 = CALL(0x128A250, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, BSFixedString, Internal::LinkedType*)(
					this, &unlinkedObject, stateName, &linkedType);
					if (!stateSuccess2) {
						linkedType.unk1 = 0;
					}
				}

				if (objectTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
					objectsToTypecheck.push_back(unlinkedObject.className);
				}
			}
			// BSScript::ObjectTypeInfo::CopyFromLinkedType
			CALL(0x1238E00, void, RE::BSScript::ObjectTypeInfo*, Internal::LinkedType*, RE::BSScript::ErrorLogger*)(
				objectTypeInfo.get(), &linkedType, errorHandler);
		}
	}
}