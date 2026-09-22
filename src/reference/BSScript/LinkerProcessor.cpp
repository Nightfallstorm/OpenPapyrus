#include "LinkerProcessor.h"

namespace Source::BSScript
{
	LinkerProcessor::~LinkerProcessor()
	{
		LOG_AND_EXIT("Unexpected cleanup of LinkerProcessor, not yet reversed!");
	}

	LinkerProcessor::LinkerProcessor(RE::BSScript::ErrorLogger* a_errorLogger, BSTHashMap<BSFixedString, BSTSmartPointer<RE::BSScript::ObjectTypeInfo> >* a_objectMap) :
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
			// LoadAndLinkClass
			CALL(0x1288080, void, LinkerProcessor*, BSFixedString&, bool)(this, className, shouldRelink);
			first = false;
		}

		// Processes objectsToTypeCheck, likely this checks objects marked for checking by the original class?
		CALL(0x128ab50, void, LinkerProcessor*)(this);

		loadedParents.clear();
		objectsToTypecheck.clear();
		processQueue.clear();
		return true;
	}
}