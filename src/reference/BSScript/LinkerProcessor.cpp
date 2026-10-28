#include "LinkerProcessor.h"

#include "Util.h"
#include "Internal/LinkedType.h"
#include "reference/Stub.h"
#include "reference/TLSTaskFlagGuard.h"

namespace
{
	using namespace RE;
	template <typename T>
	void SortByName(T* array, std::uint32_t count)
	{
		std::sort(array, array + count, [](const T& a, const T& b) {
			return _stricmp(a.name.c_str(), b.name.c_str()) < 0;
		});
	}

	template <typename T>
	void SortFuncByName(T* array, std::uint32_t count)
	{
		std::sort(array, array + count, [](const T& a, const T& b) {
			return _stricmp(a.func->GetName().c_str(), b.func->GetName().c_str()) < 0;
		});
	}

	// Writes the low `width` bits of `value` into `buffer`, starting at bit `bitPos`
	// (little-endian within each 64-bit word, matching the engine's packing).
	void WriteBits(std::uint64_t* buffer, std::uint64_t bitPos, std::uint64_t value, std::uint32_t width)
	{
		const std::uint64_t mask = (1ull << width) - 1;  // width is at most 63 (variableUserFlagCount is a 6-bit field), so no shift-by-64 case exists
		value &= mask;

		const std::uint32_t wordIndex = static_cast<std::uint32_t>(bitPos >> 6);
		const std::uint32_t bitInWord = static_cast<std::uint32_t>(bitPos & 0x3f);

		buffer[wordIndex] = (buffer[wordIndex] & ~(mask << bitInWord)) | (value << bitInWord);

		if (bitInWord + width > 64) {
			buffer[wordIndex + 1] = (buffer[wordIndex + 1] & ~(mask >> (64 - bitInWord))) | (value >> (64 - bitInWord));
		}
	}

	RE::BSScrapArray<std::uint16_t>* FindFunctionDebugLines(BSScript::UnlinkedTypes::Object& a_object, const BSFixedString& a_stateName, const BSFixedString& a_fnName, const BSScript::UnlinkedTypes::Function* a_function)
	{
		if (!static_cast<bool>(a_object.loadDebugInformation)) {
			return nullptr;
		}
		for (auto* info : a_object.functionDebugInfoList) {
			if (info->className == a_object.className && info->stateName == a_stateName &&
				info->functionName == a_fnName && info->functionType == a_function->isPropertyFunction) {
				return &info->instructionLineNumbers;
				}
		}
		return nullptr;
	}

	// TODO: Should be part of unlinked function
	void DestroyUnlinkedFunction(BSScript::UnlinkedTypes::Function* a_function)
	{
		CALL(REL::Relocation(REL::VariantID(98624, 105278, 0x12c1550)).offset(), void, BSScript::UnlinkedTypes::InstructionStream*)(&a_function->instructionStream);
		std::destroy_at(a_function);
	}
}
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
		CALL(REL::Relocation(REL::VariantID(98726, 105389, 0x12bcb70)).offset(), void, LinkerProcessor*)(this);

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
			CALL(REL::Relocation(REL::VariantID(97538, 104323, 0x12bcb70)).offset(), void, RE::BSScript::ObjectTypeInfo*, bool)(objectTypeInfo.get(), true);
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
				linkedType.memberFunctionsMap.reserve(unlinkedObject->properties.size());

				// BSScript::LinkerProcessor::ConvertProperties
				linkedType.valid &= CALL(REL::Relocation(REL::VariantID(98722, 105385, 0x12bb700)).offset(), bool, LinkerProcessor*, RE::BSScript::UnlinkedTypes::Object*, Internal::LinkedType*)(this, unlinkedObject, &linkedType);

				linkedType.valid &= ConvertStaticFunction(*unlinkedObject, linkedType);

				// BSScript::LinkerProcessor::ConvertState <- using `sEmptyStateNameC_1431D0C58
				linkedType.valid &= ConvertState(*unlinkedObject, "", linkedType);

				linkedType.stateMap.reserve(unlinkedObject->stateMap.size());

				for (const auto& [stateName, functionMap] : unlinkedObject->stateMap) {
					linkedType.valid &= ConvertState(*unlinkedObject, stateName, linkedType);
				}

				if (objectTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
					objectsToTypecheck.push_back(unlinkedObject->className);
				}
			}
			delete unlinkedObject;
			CopyFromLinkedType(objectTypeInfo, linkedType, errorHandler);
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
		a_linkedType.initialValuesMap.reserve(initialValueCount);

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
				a_linkedType.initialValuesMap.emplace(variableName, initialValue);

			declaredNames.push_back(variableName);
		}

		const BSTSmartPointer<RE::BSScript::ObjectTypeInfo> parentInfo = a_linkedType.parentTypeInfo;
		const auto parentValid = parentInfo != nullptr && parentInfo->linkedValid == BSScript::ObjectTypeInfo::LinkValidState::kLinkedValid;
		const uint32_t parentVariableCount = parentValid ? parentInfo->GetTotalNumVariables() : 0;

		a_linkedType.variableSlotMap.reserve(variableCount + parentVariableCount);
		if (parentInfo != nullptr) {
			// Injects parent's own variable first, before this object
			CALL(REL::Relocation(REL::VariantID(97533, 104318, 0x1270590)).offset(), void, RE::BSScript::ObjectTypeInfo*, BSTScrapHashMap<BSFixedString, uint32_t>*, bool)(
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
		a_linkedType.staticFunctionsMap.reserve(a_unlinkedObject.staticFunctions.size());

		bool result = true;

		for (auto& [fnName, function] : a_unlinkedObject.staticFunctions) {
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
				FindFunctionDebugLines(a_unlinkedObject, "", fnName, function),

				errorHandler,
				convertedFunction);

			if (!converted) {
				FormatAndPostErrorNoStack(errorHandler, ErrorLogger::Severity::kError, R"(Error: Unable to link types associated with static function "%s" on object "%s".)", fnName.c_str(), a_unlinkedObject.className.c_str());
				result = false;
			} else if (result) {
				a_linkedType.staticFunctionsMap.emplace(fnName, convertedFunction);
			}
		}

		return result;
	}

	bool LinkerProcessor::ConvertState(UnlinkedTypes::Object& a_unlinkedObject, const BSFixedString& a_stateName, Internal::LinkedType& a_linkedType)
	{
		bool result = true;
		BSTScrapHashMap<BSFixedString, UnlinkedTypes::Function*> stateFunctions;

		if (a_stateName.empty()) {
			stateFunctions = a_unlinkedObject.memberFunctions;
			a_unlinkedObject.memberFunctions.clear();
		} else {
			auto it = a_unlinkedObject.stateMap.find(a_stateName);
			if (it == a_unlinkedObject.stateMap.end() || it->second == nullptr) {
				FormatAndPostErrorNoStack(errorHandler, ErrorLogger::Severity::kError, R"(Error: State "%s" missing from unlinked class "%s".)", a_stateName.c_str(), a_unlinkedObject.className.c_str());
				result = false;
			} else {
				stateFunctions = *it->second;
				it->second->clear();
			}

			if (!stateFunctions.empty()) {
				const auto count = stateFunctions.size();
				if (auto linked = a_linkedType.stateMap.find(a_stateName); linked != a_linkedType.stateMap.end() && linked->second != nullptr) {
					linked->second->reserve(count);
				} else {
					auto* linkedStateFunctions = new BSTScrapHashMap<BSFixedString, BSTSmartPointer<IFunction>>();
					linkedStateFunctions->reserve(count);
					a_linkedType.stateMap.emplace(a_stateName, linkedStateFunctions);
				}
			}
		}

		static const BSFixedString kGetState("GetState");
		static const BSFixedString kGotoState("GotoState");

		for (auto& [fnName, function] : stateFunctions) {
			const bool inheritedStateFunction = (fnName == kGetState || fnName == kGotoState) &&
			                                    !a_unlinkedObject.parentClassName.empty() && a_stateName.empty();

			if (!inheritedStateFunction) {
				BSTSmartPointer<IFunction> convertedFunction;
				auto                       typeFunctor = LinkerConvertTypeFunctor(this);

				const bool converted = ConvertFunction(function, a_unlinkedObject, a_unlinkedObject.className, a_stateName, fnName,
					&a_linkedType.variableSlotMap, &typeFunctor,
					FindFunctionDebugLines(a_unlinkedObject, a_stateName, fnName, function),
					errorHandler, convertedFunction);

				if (!converted) {
					FormatAndPostErrorNoStack(errorHandler, ErrorLogger::Severity::kError, R"(Error: Unable to link types associated with function "%s" in state "%s" on object "%s".)", fnName.c_str(), a_stateName.c_str(), a_unlinkedObject.className.c_str());
					result = false;
				} else if (result) {
					CALL(REL::Relocation(REL::VariantID(98729, 105392, 0x12bd160)).offset(), void, LinkerProcessor*, BSTSmartPointer<IFunction>*, Internal::LinkedType*)(this, &convertedFunction, &a_linkedType);  // sub_14128b140
				}
			}

			DestroyUnlinkedFunction(function);
		}

		return result;
	}

	// TODO
	bool LinkerProcessor::ConvertFunction(UnlinkedTypes::Function* a_this, UnlinkedTypes::Object& a_obj, const BSFixedString& a_typeName, const BSFixedString& a_stateName, const BSFixedString& a_fnName, BSTScrapHashMap<BSFixedString, uint32_t>* a_variableSlotMap, UnlinkedTypes::ConvertTypeFunctor* a_functor, BSScrapArray<std::uint16_t>* a_debugLines, ErrorLogger* a_logger, BSTSmartPointer<IFunction>& a_convertedFunction)
	{
		using func_t = decltype(&LinkerProcessor::ConvertFunction);
		static REL::Relocation<func_t> func{ REL::VariantID(98647, 105302, 0x12c3a80) };
		return func(a_this, a_obj, a_typeName, a_stateName, a_fnName, a_variableSlotMap, a_functor, a_debugLines, a_logger, a_convertedFunction);
	}

	void LinkerProcessor::CopyFromLinkedType(BSTSmartPointer<ObjectTypeInfo>& a_this, Internal::LinkedType& a_linkedType, ErrorLogger* a_errorLogger)
	{
		if (a_this->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedInvalid || a_this->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError, R"(error: Trying to link class %s that's already linked. Ignoring second attempt. Use Clear(true) if you really want to replace the data.)", a_this->name.c_str());
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk17);
		auto originalData = a_this->GetUnlinkedFunctionIter();
		a_this->data = nullptr;

		a_this->parentTypeInfo = a_linkedType.parentTypeInfo;
		BSScrapArray<BSFixedString> userFlagNamesByBitIndex;
		userFlagNamesByBitIndex.reserve(a_linkedType.userFlagMap.size());

		for (auto& [flagName, bitIndex] : a_linkedType.userFlagMap) {
			const auto index = static_cast<std::uint32_t>(bitIndex);

			while (userFlagNamesByBitIndex.size() <= index) {
				userFlagNamesByBitIndex.emplace_back();
			}

			userFlagNamesByBitIndex[index] = flagName;
		}

		a_this->docString = a_linkedType.docString;
		a_this->userFlagCount = userFlagNamesByBitIndex.size();
		a_this->variableCount = a_linkedType.variableTypeMap.size();
		a_this->propertyCount       = a_linkedType.propertiesMap.size();
		a_this->staticFunctionCount = a_linkedType.staticFunctionsMap.size();
		a_this->emptyStateMemberFunctionCount = a_linkedType.memberFunctionsMap.size();
		a_this->namedStateCount               = a_linkedType.stateMap.size();
		a_this->initialValueCount = a_linkedType.initialValuesMap.size();
		a_this->autoStateIndex = a_this->namedStateCount;  // placeholder; overwritten later by the binary search for a_linkedType->autoStateName

		bool allCountsFit = true;

		if (a_this->userFlagCount != userFlagNamesByBitIndex.size()) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
				"error: Class %s overflowed the user flag count field while linking. The class is "
				"marked as invalid. A programmer must adjust the bit field sizes",
				a_this->name.c_str());
			allCountsFit = false;
		}

		if (a_this->variableCount != a_linkedType.variableTypeMap.size()) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
				"error: Class %s overflowed the variable count field while linking. The class is "
				"marked as invalid. A programmer must adjust the bit field sizes",
				a_this->name.c_str());
			allCountsFit = false;
		}

		if (a_this->propertyCount != a_linkedType.propertiesMap.size()) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
				"error: Class %s overflowed the property count field while linking. The class is "
				"marked as invalid. A programmer must adjust the bit field sizes",
				a_this->name.c_str());
			allCountsFit = false;
		}

		if (a_this->staticFunctionCount != a_linkedType.staticFunctionsMap.size()) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
				"error: Class %s overflowed the static count field while linking. The class is "
				"marked as invalid. A programmer must adjust the bit field sizes",
				a_this->name.c_str());
			allCountsFit = false;
		}

		if (a_this->emptyStateMemberFunctionCount != a_linkedType.memberFunctionsMap.size()) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
				"error: Class %s overflowed the empty state function count field while linking. "
				"The class is marked as invalid. A programmer must adjust the bit field sizes",
				a_this->name.c_str());
			allCountsFit = false;
		}

		if (a_this->namedStateCount != a_linkedType.stateMap.size() ||
	a_this->autoStateIndex /* still == namedStateCount here, pre-binary-search placeholder */ != a_this->namedStateCount) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
				"error: Class %s overflowed the named state count field(s) while linking. The "
				"class is marked as invalid. A programmer must adjust the bit field sizes",
				a_this->name.c_str());
			allCountsFit = false;
	}

		if (a_this->initialValueCount != a_linkedType.initialValuesMap.size()) {
			FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
				"error: Class %s overflowed the initial value count field while linking. The "
				"class is marked as invalid. A programmer must adjust the bit field sizes",
				a_this->name.c_str());
			allCountsFit = false;
		}

		std::uint32_t variableFlagsUnion = 0;
		for (auto& [varName, flagsValue] : a_linkedType.variableFlagsMap) {
			variableFlagsUnion |= flagsValue;
		}

		a_this->variableUserFlagCount = static_cast<std::uint32_t>(std::bit_width(variableFlagsUnion));

		// Total data-blob size: sum of every region's slot count (*8 bytes/slot),
		// plus the bit-packed per-variable-flags region appended at the end.
		std::uint32_t totalDataSize =
			((a_this->propertyCount * 3 + a_this->initialValueCount) * 3
				+ ((a_this->namedStateCount + a_this->variableCount) << 1)
				+ a_this->staticFunctionCount
				+ a_this->userFlagCount
				+ a_this->emptyStateMemberFunctionCount) << 3;

		// Bit-packed variable-flags region, rounded up to a 4-byte boundary.
		totalDataSize += ((a_this->variableCount * a_this->variableUserFlagCount) + 31) >> 3 & ~3;

		for (auto& [stateName, stateFunctions] : a_linkedType.stateMap) {
			const auto stateFunctionCount = stateFunctions->size();

			if (stateFunctionCount > 0x1ff) {
				FormatAndPostErrorNoStack(a_errorLogger, ErrorLogger::Severity::kError,
					"error: Class %s overflowed the function count field of state '%s' while "
					"linking. The class is marked as invalid. A programmer must adjust the "
					"bit field sizes",
					a_this->name.c_str(), stateName.c_str());
				allCountsFit = false;
			}

			totalDataSize += stateFunctionCount << 3;  // append this state's function-pointer slots to the running total
		}

		if (allCountsFit) {
			a_this->data = (totalDataSize == 0) ? nullptr : RE::malloc(totalDataSize);
			if (a_this->data) {
				std::memset(a_this->data, 0, totalDataSize);
			}


			for (std::uint32_t flagIndex = 0; flagIndex < a_this->GetNumUserFlags(); ++flagIndex) {
				auto* slot = &a_this->GetUserFlagIter()[flagIndex];
				if (slot != nullptr) {
					reinterpret_cast<BSFixedString&>(slot->data) = userFlagNamesByBitIndex[flagIndex];
					if (((a_linkedType.userFlags >> flagIndex) & 1) != 0) {
						slot->data |= ObjectTypeInfo::UserFlagInfo::kSetOnObject;
					}
				}
			}

			// Only region 8 has no accessor — still manual:
			auto* variableFlagsBitArray = reinterpret_cast<std::uint64_t*>(a_this->GetNamedStateIter() + a_this->GetNumNamedStates());

			auto* variableInfo = a_this->GetVariableIter();  // i_9

			std::size_t index = 0;
			for (auto& [varName, varType] : a_linkedType.variableTypeMap) {
				variableInfo[index].name = varName;
				variableInfo[index].type = varType;
				++index;
			}

			if (a_this->GetNumVariables() > 1) {
				SortByName(variableInfo, a_this->GetNumVariables());
			}

			auto* initialValueInfo = a_this->GetInitialValueIter();

			index = 0;
			for (auto& [varName, initialArg] : a_linkedType.initialValuesMap) {
				std::uint32_t variableIndex = 0;
				if (auto it = a_linkedType.variableSlotMap.find(varName); it != a_linkedType.variableSlotMap.end()) {
					variableIndex = it->second;
				}

				initialValueInfo[index].variableIndex = variableIndex;
				initialValueInfo[index].initialValue  = initialArg;
				++index;
			}

			auto* propertyInfo = a_this->GetPropertyIter();

			index = 0;
			for (auto& [propName, propTypeInfo] : a_linkedType.propertiesMap) {
				propertyInfo[index].name = propName;
				propertyInfo[index].info = propTypeInfo;
				++index;
			}

			if (a_this->GetNumProperties() > 1) {
				SortByName(propertyInfo, a_this->GetNumProperties());
			}

			auto* globalFuncInfo = a_this->GetGlobalFuncIter();

			index = 0;
			for (auto& [funcName, func] : a_linkedType.staticFunctionsMap) {
				globalFuncInfo[index].func = func;
				++index;
			}

			if (a_this->GetNumGlobalFuncs() > 1) {
				SortFuncByName(globalFuncInfo, a_this->GetNumGlobalFuncs());
			}

			auto* memberFuncInfo = a_this->GetMemberFuncIter();

			index = 0;
			for (auto& [funcName, func] : a_linkedType.memberFunctionsMap) {
				memberFuncInfo[index].func = func;
				++index;
			}

			if (a_this->GetNumMemberFuncs() > 1) {
				SortFuncByName(memberFuncInfo, a_this->GetNumMemberFuncs());
			}

			if (a_this->variableUserFlagCount != 0) {
				const std::uint32_t W = a_this->variableUserFlagCount;
				auto* bitArray = variableFlagsBitArray;

				std::uint64_t bitPos = 0;
				for (std::uint32_t i = 0; i < a_this->GetNumVariables(); ++i) {
					std::uint32_t flags = 0;
					if (auto it = a_linkedType.variableFlagsMap.find(variableInfo[i].name); it != a_linkedType.variableFlagsMap.end()) {
						flags = it->second;
					}

					WriteBits(bitArray, bitPos, flags, W);
					bitPos += W;
				}
			}

			auto* namedStateInfo = a_this->GetNamedStateIter();  // rcx_88

			index = 0;
			for (auto& [stateName, stateFunctions] : a_linkedType.stateMap) {
				namedStateInfo[index].name = stateName;
				++index;
			}

			if (a_this->GetNumNamedStates() > 1) {
				SortByName(namedStateInfo, a_this->GetNumNamedStates());  // sub_14123b4f0
			}

			const std::uint32_t W = a_this->variableUserFlagCount;
			const std::uint32_t byteSize = ((a_this->GetNumVariables() * W + 31) >> 3) & ~3u;
			auto* functionCursor = reinterpret_cast<ObjectTypeInfo::NamedStateInfo::Func*>(
	reinterpret_cast<std::byte*>(variableFlagsBitArray) + byteSize);

			for (std::uint32_t i = 0; i < a_this->GetNumNamedStates(); ++i) {
				auto& stateEntry = namedStateInfo[i];

				BSTScrapHashMap<BSFixedString, BSTSmartPointer<IFunction>>* stateFunctions = nullptr;
				if (auto it = a_linkedType.stateMap.find(stateEntry.name); it != a_linkedType.stateMap.end()) {
					stateFunctions = it->second;
				}

				const auto funcCount = stateFunctions->size();

				stateEntry.memberFunctionCount  = funcCount;
				stateEntry.memberFunctionOffset = static_cast<std::uint32_t>(
					reinterpret_cast<std::uintptr_t>(functionCursor) - reinterpret_cast<std::uintptr_t>(&stateEntry));

				std::size_t funcIndex = 0;
				for (auto& [funcName, func] : *stateFunctions) {
					functionCursor[funcIndex].func = func;
					++funcIndex;
				}

				if (funcCount > 1) {
					SortFuncByName(functionCursor, funcCount);
				}

				functionCursor += funcCount;
			}

			if (!a_linkedType.autoStateName.empty()) {
				std::uint32_t lo = 0, hi = a_this->GetNumNamedStates();
				const ObjectTypeInfo::NamedStateInfo* found = nullptr;

				while (lo < hi) {
					const auto mid = (lo + hi) / 2;
					const int cmp = _stricmp(a_linkedType.autoStateName.c_str(), namedStateInfo[mid].name.c_str());
					if (cmp < 0)       hi = mid;
					else if (cmp == 0) { found = &namedStateInfo[mid]; break; }
					else               lo = mid + 1;
				}

				if (found != nullptr) {
					a_this->autoStateIndex = static_cast<std::uint32_t>(found - namedStateInfo);
				}
			}

			if (!a_linkedType.valid) {
				a_this->linkedValid = RE::BSScript::ObjectTypeInfo::LinkValidState::kLinkedInvalid;
			} else {
				a_this->linkedValid = RE::BSScript::ObjectTypeInfo::LinkValidState::kLinkedValid;
			}
		} else {
			a_this->userFlagCount = 0;
			a_this->variableCount = 0;
			a_this->variableUserFlagCount = 0;
			a_this->initialValueCount = 0;
			a_this->propertyCount = 0;
			a_this->staticFunctionCount = 0;
			a_this->emptyStateMemberFunctionCount = 0;
			a_this->namedStateCount = 0;
			a_this->autoStateIndex = 0;
			a_this->linkedValid = ObjectTypeInfo::LinkValidState::kLinkedInvalid;
		}

		for (auto* node = originalData; node != nullptr; ) {
			if (allCountsFit) {
				a_this->BindNativeMethod(node->func.get(), a_errorLogger);
			}
			auto* next = node->next;
			node->func = nullptr;
			RE::free(node);
			node = next;
		}
	}
}