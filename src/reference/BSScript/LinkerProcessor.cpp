#include "LinkerProcessor.h"

#include "Util.h"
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
		newLinkerProcessor->loader = loader;
		GetStaticTLSData()->taskFlag = originalFlag;
		return newLinkerProcessor;
	}

	void LinkerProcessor::SetLoader(RE::BSScript::ILoader* a_loader) { loader = a_loader; }

	bool LinkerProcessor::Process(const BSFixedString& a_className)
	{
		if (REL::Module::IsAE()) {
			return CALL(0x14de9a0, bool, LinkerProcessor*, const BSFixedString&)(this, a_className);
		}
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
		const auto shouldLink = linkStatus == BSScript::ObjectTypeInfo::LinkValidState::kNotLinked ||
		                        (relink && linkStatus != ObjectTypeInfo::LinkValidState::kCurrentlyLinking);
		if (shouldLink) {
			// ObjectTypeInfo::Clear(bool)
			CALL(0x12386d0, void, RE::BSScript::ObjectTypeInfo*, bool)(objectTypeInfo.get(), true);
			Internal::LinkedType linkedType{};
			linkedType.valid = false;
			linkedType.className = a_className;
			linkedType.userFlags = 0;

			objectTypeInfo->linkedValid = ObjectTypeInfo::LinkValidState::kCurrentlyLinking;
			const auto unlinkedObject = UnlinkedTypes::Object::Create();
			bool success = this->loader->GetClass(a_className.c_str(), *unlinkedObject);
			if (!success) {
				linkedType.valid = false;
			} else {
				linkedType.valid = true;
				linkedType.valid &= LinkParentClass(linkedType, unlinkedObject->parentClassName);
				linkedType.userFlags = unlinkedObject->userFlags;
				linkedType.docString = unlinkedObject->docString;
				linkedType.autoStateName = unlinkedObject->autoStateName;
				linkedType.userFlagMap.clear();
				for (const auto& [flag, data] : unlinkedObject->userFlagMap) {
					linkedType.userFlagMap.emplace(flag, data);
				}
				// BSScript::LinkerProcessor::ConvertObjectVariables
				linkedType.valid &= ConvertObjectVariables(*unlinkedObject, linkedType);

				// Logic looks to be pre-emptive hashmap reservation, but requires private member access
				// Probably safe to keep commented out, at cost of some performance during link time
				// ReverseImpl_14128E90(linkedType.unk16, (unlinkedObject.properties.size() * 2 - unlinkedObject.memberFunctions.free))
				linkedType.unk16.reserve(unlinkedObject->properties.size());

				// BSScript::LinkerProcessor::ConvertProperties
				//linkedType.unk1 &= ConvertProperties(unlinkedObject, linkedType);
				linkedType.valid &= CALL(0x12896E0, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, Internal::LinkedType*)(this, unlinkedObject, &linkedType);

				// BSScript::LinkerProcessor::ConvertStaticFunctions
				linkedType.valid &= ConvertStaticFunction(*unlinkedObject, linkedType);

				// BSScript::LinkerProcessor::ConvertState <- using `sEmptyStateNameC_1431D0C58
				const auto emptyString = BSFixedString("");
				linkedType.valid &= CALL(0x128A250, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, BSFixedString, Internal::LinkedType*)(
					this, unlinkedObject, emptyString, &linkedType);
				/*
				*+0x37e                BSTHashMap::ReverseImpl_14128e2f0(this: &linkedType.unk17._pad_08,
				+0x37e                    unlinkedObject.stateMap._capacity - unlinkedObject.stateMap._free)
				*/

				for (const auto& [stateName, functionMap] : unlinkedObject->stateMap) {
					// BSScript::LinkerProcessor::ConvertState
					linkedType.valid &= CALL(0x128A250, bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, BSFixedString, Internal::LinkedType*)(
						this, unlinkedObject, stateName, &linkedType);
				}

				if (objectTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
					objectsToTypecheck.push_back(unlinkedObject->className);
				}
			}
			delete unlinkedObject;
			// BSScript::ObjectTypeInfo::CopyFromLinkedType
			CALL(0x1238E00, void, RE::BSScript::ObjectTypeInfo*, Internal::LinkedType*, RE::BSScript::ErrorLogger*)(
				objectTypeInfo.get(), &linkedType, errorHandler);
		}
	}

	bool LinkerProcessor::LinkParentClass(
		Internal::LinkedType& a_linkedType,
		BSFixedString& a_parentClassName)
	{
		if (a_parentClassName.empty()) {
			// No parent class, nothing to do
			a_linkedType.parentTypeInfo = nullptr;
			return true;
		}

		const bool circular = a_parentClassName == a_linkedType.className ||
		                      std::ranges::any_of(loadedParents, [a_parentClassName](const BSFixedString& className) { return a_parentClassName == className; });

		if (circular) {
			char message[0x400];
			snprintf(message, sizeof(message),
				"Error: Class \"%s\" found more then once in objects derived "
				"from \"%s\" - circular inheritance isn't allowed.",
				a_parentClassName.c_str(), a_linkedType.className.c_str());
			this->errorHandler->PostErrorImpl(message, RE::BSScript::ErrorLogger::Severity::kError);
			return false;
		}

		const auto parentEntry = classMap->find(a_parentClassName);

		const bool alreadyLinked = parentEntry != classMap->end() && parentEntry->second != nullptr &&
		                           parentEntry->second->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid;

		if (alreadyLinked) {
			// Parent already linked, just use it directly
			a_linkedType.parentTypeInfo = parentEntry->second;
			return true;
		}

		loadedParents.push_back(a_linkedType.className);
		LoadAndLinkClass(a_parentClassName, false);
		loadedParents.pop_back();

		const auto parentInfo = this->classMap->find(a_parentClassName)->second;

		const bool parentLinked = parentInfo != nullptr && parentInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid;

		if (parentLinked) {
			a_linkedType.parentTypeInfo = parentInfo;
		} else {
			char message[0x400];
			snprintf(message, sizeof(message),
				R"(Error: Unable to link "%s" - the parent of "%s".)",
				a_parentClassName.c_str(), a_linkedType.className.c_str());
			this->errorHandler->PostErrorImpl(message, RE::BSScript::ErrorLogger::Severity::kError);
		}

		return parentLinked;
	}

	bool LinkerProcessor::ConvertObjectVariables(
		RE::BSScript::UnlinkedTypes::Object& a_unlinkedObject,
		Internal::LinkedType& a_linkedType)
	{
		bool result = true;

		const uint32_t variableCount = a_unlinkedObject.variables.size();
		const uint32_t initialValueCount = a_unlinkedObject.initialVariableValues.size();

		a_linkedType.variableTypeMap.reserve(variableCount);
		a_linkedType.variableFlagsMap.reserve(variableCount);
		a_linkedType.initialValueMap.reserve(initialValueCount);

		BSTArray<BSFixedString> declaredNames;
		declaredNames.reserve(variableCount);

		for (auto& [variableName, variableData] : a_unlinkedObject.variables) {
			BSFixedString typeName = variableData.typeName;
			uint64_t variableFlags = variableData.flags;

			RE::BSScript::ByteCode::Argument initialArg = {}; // default: kNone (type == 0)
			// TODO: Arg is not full 0 initialized, this is a workaround
			std::memset((void*)&initialArg, 0, sizeof(RE::BSScript::ByteCode::Argument));
			if (auto initialValue = a_unlinkedObject.initialVariableValues.find(variableName); initialValue != a_unlinkedObject.initialVariableValues.end()) {
				initialArg.type = initialValue->second.type;
				if (initialValue->second.type == RE::BSScript::ByteCode::Argument::Type::kString || initialValue->second.type == RE::BSScript::ByteCode::Argument::Type::kIdentifier) {
					initialArg.value.string = initialValue->second.value.string;
				} else {
					// We could copy by each type, but this is sufficient
					*reinterpret_cast<uint64_t*>(&initialArg.value) = *reinterpret_cast<uint64_t*>(&initialValue->second.value);
				}
			}

			RE::BSScript::TypeInfo declaredType;
			// LinkerProcessor::ConvertVariableType
			const bool convertVariableTypeResult = ConvertVariableType(typeName, declaredType);

			if (!convertVariableTypeResult) {
				char message[0x400];
				std::snprintf(message, 0x400, R"(Error: Unable to link type of variable "%s" on object "%s")",
					variableName.c_str(), a_unlinkedObject.className.c_str());
				errorHandler->PostErrorImpl(message, RE::BSScript::ErrorLogger::Severity::kError);
				result = false;
			}

			// Convert the literal Argument into a runtime BSScript::Variable.
			RE::BSScript::Variable initialValue = {}; // default: None
			switch (initialArg.type) {
			case RE::BSScript::ByteCode::Argument::Type::kNone:
				break;
			case RE::BSScript::ByteCode::Argument::Type::kString:
				initialValue.SetString(initialArg.value.string);
				break;
			case RE::BSScript::ByteCode::Argument::Type::kInt:
				initialValue.SetUInt(initialArg.value.i); // TODO: Validate signed and unsigned ints, this
				break;
			case RE::BSScript::ByteCode::Argument::Type::kFloat:
				initialValue.SetFloat(initialArg.value.f);
				break;
			case RE::BSScript::ByteCode::Argument::Type::kBool:
				initialValue.SetBool(initialArg.value.b);
				break;
			default:
				char message[0x400];
				std::snprintf(message, 0x400, R"(Error: Unable to convert the initial value for variable "%s" on object "%s")",
					variableName.c_str(), a_unlinkedObject.className.c_str());
				errorHandler->PostErrorImpl(message, RE::BSScript::ErrorLogger::Severity::kError);
				result = false;
				break;
			}

			if (!declaredType.IsObject() && !initialValue.IsNoneObject() && !initialValue.IsType(declaredType)) {
				char message[0x400];
				std::snprintf(message, 0x400, R"(Error: Initial value for variable "%s" on object "%s" does not match variable's type")",
					variableName.c_str(), a_unlinkedObject.className.c_str());
				errorHandler->PostErrorImpl(message, RE::BSScript::ErrorLogger::Severity::kError);
				result = false;
				initialValue = RE::BSScript::Variable();
			}

			a_linkedType.variableTypeMap.emplace(variableName, declaredType);

			if (variableFlags != 0)
				a_linkedType.variableFlagsMap.emplace(variableName, variableFlags);

			if (initialValue.IsType(declaredType) && !initialValue.IsNoneObject())
				a_linkedType.initialValueMap.emplace(variableName, initialValue);

			declaredNames.push_back(variableName);
		}

		const BSTSmartPointer<RE::BSScript::ObjectTypeInfo> parentInfo = a_linkedType.parentTypeInfo;
		const auto parentValid = parentInfo != nullptr && parentInfo->linkedValid == BSScript::ObjectTypeInfo::LinkValidState::kLinkedValid;
		const uint32_t parentVariableCount = parentValid ? parentInfo->GetTotalNumVariables() : 0;

		a_linkedType.variableSlotMap.reserve(variableCount + parentVariableCount);
		if (parentInfo != nullptr) {
			// Injects parent's own variable first, before this object
			CALL(0x12380e0, void, RE::BSScript::ObjectTypeInfo*, BSTScrapHashMap<BSFixedString, uint32_t>*, bool)(
				parentInfo.get(), &a_linkedType.variableSlotMap, true);
		}

		auto case_insensitive_less = [](const BSFixedString& a, const BSFixedString& b) {
			auto aView = std::string_view(a.c_str());
			auto bView = std::string_view(b.c_str());
			return std::ranges::lexicographical_compare(aView, bView, [](unsigned char c1, unsigned char c2) {
				return std::tolower(c1) < std::tolower(c2);
			});
		};
		std::ranges::sort(declaredNames, case_insensitive_less);

		const auto nextSlot = parentVariableCount;
		for (uint32_t i = 0; i < declaredNames.size(); i++) {
			a_linkedType.variableSlotMap.emplace(declaredNames[i], nextSlot + i);
		}

		return result;
	}

	namespace
	{
		// TODO: Use the CLIB type over this temporary one
		class LinkerConvertTypeFunctor : public UnlinkedTypes::ConvertTypeFunctor
		{
		public:
			~LinkerConvertTypeFunctor() override = default; // 00

			explicit LinkerConvertTypeFunctor(LinkerProcessor* a_linkerProcessor) :
				linker(a_linkerProcessor) {}

			bool ConvertVariableType(BSFixedString* a_typeAsString, TypeInfo& a_typeOut) override
			{
				return linker->ConvertVariableType(*a_typeAsString, a_typeOut);
			}; // 01 - This just jumps to LinkerProcessor::ConvertVariableType

			// members
			LinkerProcessor* linker; // 08
		};
	}

	static_assert(sizeof(LinkerConvertTypeFunctor) == 0x10);

	bool LinkerProcessor::ConvertVariableType(const BSFixedString& a_typeName, TypeInfo& a_outType)
	{
		static const BSFixedString kNone("NONE");
		static const BSFixedString kString("STRING");
		static const BSFixedString kInt("INT");
		static const BSFixedString kFloat("FLOAT");
		static const BSFixedString kBool("BOOL");

		BSFixedString baseName = a_typeName;
		bool isArray = false;
		if (a_typeName.contains("[]")) {
			isArray = true;
			baseName = std::string(a_typeName.c_str(), a_typeName.length() - 2);
		}

		if (baseName == kNone) {
			a_outType = TypeInfo{};
			return true;
		}
		if (baseName == kString) {
			a_outType = TypeInfo(isArray ? TypeInfo::RawType::kStringArray : TypeInfo::RawType::kString);
			return true;
		}
		if (baseName == kInt) {
			a_outType = TypeInfo(isArray ? TypeInfo::RawType::kIntArray : TypeInfo::RawType::kInt);
			return true;
		}
		if (baseName == kFloat) {
			a_outType = TypeInfo(isArray ? TypeInfo::RawType::kFloatArray : TypeInfo::RawType::kFloat);
			return true;
		}
		if (baseName == kBool) {
			a_outType = TypeInfo(isArray ? TypeInfo::RawType::kBoolArray : TypeInfo::RawType::kBool);
			return true;
		}

		// Custom class
		BSTSmartPointer<ObjectTypeInfo> resolvedType = nullptr;

		if (const auto it = classMap->find(baseName); it != classMap->end() && it->second != nullptr) {
			resolvedType = it->second;
		} else {
			resolvedType = BSTSmartPointer(new ObjectTypeInfo(baseName));
			classMap->emplace(baseName, resolvedType);
			processQueue.push_back(baseName);
		}

		if (resolvedType && resolvedType->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedInvalid) {
			a_outType = TypeInfo{};
			return false;
		}

		auto typePtr = static_cast<std::uintptr_t>(resolvedType->GetRawType());
		if (isArray) {
			typePtr = typePtr |= 1;
		}
		a_outType = TypeInfo(static_cast<TypeInfo::RawType>(typePtr));
		return true;
	}

	bool LinkerProcessor::ConvertStaticFunction(UnlinkedTypes::Object& a_unlinkedObject, Internal::LinkedType& a_linkedType)
	{
		a_linkedType.staticFunctions.reserve(a_unlinkedObject.staticFunctions.size());

		bool result = true;

		for (auto& [fnName, function] : a_unlinkedObject.staticFunctions) {
			// find debug info for this static function, if the object was compiled with it
			auto findDebugInfo = [&]() -> BSScrapArray<uint16_t>* {
				if (!static_cast<bool>(a_unlinkedObject.loadDebugInformation)) {
					return nullptr;
				}
				for (const auto& info : a_unlinkedObject.functionDebugInfoList) {
					if (info->className == a_unlinkedObject.className &&
					    info->stateName.empty() &&
					    info->functionName == fnName &&
					    info->functionType == function->isPropertyFunction) {
						return &info->instructionLineNumbers;
					}
				}
				return nullptr;
			};

			// "just calls ConvertVariableType when invoked" -- injected so ConvertFunction can resolve
			// the return type, every parameter's type, and every local variable's type without needing
			// a direct dependency on LinkerProcessor itself
			auto typeFunctor = LinkerConvertTypeFunctor(this);

			BSTSmartPointer<IFunction> convertedFunction;
			bool converted = ConvertFunction(
				function,         // this -- the UnlinkedTypes::Function being converted
				a_unlinkedObject, // a_className's owning object
				a_unlinkedObject.className,
				"",           // a_stateName -- static functions live in the empty state
				fnName,       // a_functionName
				nullptr,      // variable slot map -- static functions have no `self`
				&typeFunctor, // type-name -> TypeInfo resolver, called once per return/param/local type
				findDebugInfo(),
				errorHandler,
				convertedFunction);

			if (!converted) {
				FormatAndPostErrorNoStack(errorHandler, ErrorLogger::Severity::kError, R"(Error: Unable to link types associated with static function "%s" on object "%s".)", fnName.c_str(), a_unlinkedObject.className.c_str());
				result = false;
			} else if (result) {
				a_linkedType.staticFunctions.emplace(fnName, convertedFunction);
			}
		}

		return result;
	}

	// TODO
	bool LinkerProcessor::ConvertFunction(UnlinkedTypes::Function* a_this, UnlinkedTypes::Object& a_obj, const BSFixedString& a_typeName, const BSFixedString& a_stateName, const BSFixedString& a_fnName, void* a_unkSlotMap, UnlinkedTypes::ConvertTypeFunctor* a_functor, BSScrapArray<std::uint16_t>* a_debugLines, ErrorLogger* a_logger, BSTSmartPointer<IFunction>& a_convertedFunction)
	{
		using func_t = decltype(&LinkerProcessor::ConvertFunction);
		static REL::Relocation<func_t> func{ REL::Offset(0x1282A30) };
		return func(a_this, a_obj, a_typeName, a_stateName, a_fnName, a_unkSlotMap, a_functor, a_debugLines, a_logger, a_convertedFunction);
	}
}