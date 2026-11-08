#include "VirtualMachine.h"

#include <utility>

#include "RawFuncCallQuery.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"

#undef GetObject
namespace Source::BSScript::Internal
{
	VMHandle VirtualMachine::GetBoundHandle(const BSTSmartPointer<Object>& a_objPtr) const
	{
		BREADCRUMB()
		if (a_objPtr != nullptr) {
			return a_objPtr->GetHandle();
		}
		return handlePolicy->EmptyHandle();
	}

	bool VirtualMachine::TypeCanBeBound(const BSFixedString& a_className, const VMHandle a_handle)
	{
		if (a_handle == handlePolicy->EmptyHandle()) {
			return false;
		}

		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectTypeInfo;

		if (!GetScriptObjectType1(a_className, objectTypeInfo)) {
			return false;
		}

		VMTypeID typeId = 0;
		while (objectTypeInfo != nullptr) {
			if (GetTypeIDForScriptObject(objectTypeInfo->name, typeId)) {
				return handlePolicy->HandleIsType(typeId, a_handle);
			}
			objectTypeInfo = objectTypeInfo->parentTypeInfo;
		}

		return false;
	}

	void VirtualMachine::BindObject(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		HandleLoadedBinding(a_objPtr, a_handle, a_diskLoaded);

		bool typeMatches = false;
		auto typeInfo = a_objPtr->type;
		if (typeInfo == nullptr) {
			a_objPtr->handleRef.ChangeHandle(handlePolicy->EmptyHandle());
			return;
		}

		while (typeInfo != nullptr) {
			if (VMTypeID typeId = 0; GetTypeIDForScriptObject(typeInfo->name, typeId)) {
				typeMatches = handlePolicy->HandleIsType(typeId, a_handle);
			}

			if (typeMatches) {
				break;
			}

			typeInfo = typeInfo->parentTypeInfo;
		}

		if (!typeMatches) {
			a_objPtr->handleRef.ChangeHandle(handlePolicy->EmptyHandle());
		}
	}

	void VirtualMachine::HandleLoadedBinding(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		BSSpinLockGuard  scriptLock(attachedScriptsLock);

		// First, erase object from existing VMHandle
		auto currentHandle = a_objPtr->GetHandle();
		if (attachedScripts.find(currentHandle) != attachedScripts.end()) {
			auto& currentScripts = attachedScripts.find(currentHandle)->second;
			for (auto& script : currentScripts) {
				if (script.get() == a_objPtr.get()) {
					currentScripts.erase(&script);
					break;
				}
			}
			if (currentScripts.empty()) {
				attachedScripts.erase(currentHandle);
			}
		}

		// Second, get or create the new VMHandle script array
		if (attachedScripts.find(a_handle) == attachedScripts.end()) {
			auto newScripts = BSTSmallSharedArray<AttachedScript>();
			attachedScripts.emplace(a_handle, newScripts);
		}

		// Third, push the new object and move handles
		auto& handleScripts = attachedScripts.find(a_handle)->second;

		const auto newScript = AttachedScript(a_objPtr, a_diskLoaded);
		handleScripts.push_back(newScript);

		a_objPtr->handleRef.ChangeHandle(a_handle);
	}

	void VirtualMachine::RemoveAllBoundObjects(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		BSSpinLockGuard  scriptGuard(attachedScriptsLock);
		const auto&      scripts = attachedScripts.find(a_handle);
		if (scripts == attachedScripts.end()) {
			return;
		}

		for (auto& object : scripts->second) {
			if (object.get() != nullptr) {
				object->ReleaseProperties();
			}
		}

		attachedScripts.erase(a_handle);
	}

	void VirtualMachine::RemoveAllDiskLoadedBoundObjects(const VMHandle a_handle)
	{
		BSSpinLockGuard scriptGuard(attachedScriptsLock);
		const auto&     scripts = attachedScripts.find(a_handle);
		if (scripts == attachedScripts.end()) {
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		auto& attachedScriptsArray = scripts->second;

		for (auto script = attachedScriptsArray.begin(); script != attachedScriptsArray.end();) {
			if (script->DiskLoaded()) {
				if (auto* object = script->get()) {
					object->ReleaseProperties();
				}
				script = attachedScriptsArray.erase(script);
			} else {
				++script;
			}
		}

		if (attachedScriptsArray.empty()) {
			attachedScripts.erase(a_handle);
		}
	}

	void VirtualMachine::HandleCObjectDeletion(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  scriptGuard(attachedScriptsLock);

		if (attachedScripts.find(a_handle) == attachedScripts.end()) {
			return;
		}

		const auto emptyHandle = handlePolicy->EmptyHandle();

		const auto& scripts = attachedScripts.find(a_handle)->second;
		for (auto& script : scripts) {
			if (script.get() == nullptr) {
				continue;
			}
			// Someone still holding claim to this object, await cleanup
			if (script->handleRef.GetRef() > 1) {
				script.get()->handleRef.ChangeHandle(emptyHandle);
				objectsAwaitingCleanup.emplace_back(script.get());
			}
		}

		attachedScripts.erase(a_handle);
	}

	void VirtualMachine::UnbindObject(const BSTSmartPointer<Object>& a_objPtr)
	{
		BREADCRUMB()
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		bool objectQueued = false;
		{
			BSSpinLockGuard guard(queuedUnbindLock);
			for (auto& unbind : queuedUnbinds) {
				if (unbind.obj == a_objPtr) {
					unbind.refCount--;
					if (unbind.refCount == 0) {
						queuedUnbinds.erase(&unbind);
					} else {
						objectQueued = true;
					}
					break;
				}
			}
		}

		if (objectQueued) {
			// Someone still has a claim to this object, do not free right away
			return;
		}

		const auto type = a_objPtr->type;
		{
			BSSpinLockGuard typeInfoGuard(typeInfoLock);
			if (!std::ranges::contains(typesToUnload, type)) {
				typesToUnload.push_back(type);
			}
		}

		const VMHandle emptyHandle = handlePolicy->EmptyHandle();
		const VMHandle objHandle = a_objPtr->GetHandle();
		if (objHandle == emptyHandle) {
			return;
		}

		BSSpinLockGuard scriptGuard(attachedScriptsLock);

		if (auto it = attachedScripts.find(objHandle); it != attachedScripts.end()) {
			auto& scripts = it->second;
			for (auto& script : scripts) {
				if (script.get() == a_objPtr.get()) {
					scripts.erase(&script);
					break;
				}
			}
			if (scripts.empty()) {
				attachedScripts.erase(objHandle);
			}
		}

		a_objPtr->handleRef.ChangeHandle(emptyHandle);
		objectsAwaitingCleanup.push_back(a_objPtr);
	}

	bool VirtualMachine::CreateObjectWithProperties(const BSFixedString& a_className, std::uint32_t a_numProperties, BSTSmartPointer<Object>& a_objPtr)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		a_objPtr = nullptr;

		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type = nullptr;
		bool                                          success = GetScriptObjectType1(a_className, type);

		if (!success) {
			return false;
		}

		a_objPtr = BSTSmartPointer(new(type->GetTotalNumVariables()) Object(type, handlePolicy, a_numProperties));
		objectBindPolicy->BindObject(a_objPtr, handlePolicy->EmptyHandle());
		a_objPtr->Initialize();

		return true;
	}

	bool VirtualMachine::InitObjectProperties(BSTSmartPointer<Object>& a_objPtr, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, bool a_arg3)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		if (a_objPtr == nullptr) {
			return false;
		}

		// We use source-level `ObjectTypeInfo` as temporary sub-class as part of source engine recreation, so we have to do an odd re-cast to compensate
		const auto type = BSTSmartPointer(a_objPtr->type.get());

		auto self = Variable();
		self.SetObject(a_objPtr);

		for (const auto& [propertyName, initialValue] : a_propertyMap) {
			a_objPtr->remainingPropsToInit -= 1;
			BSTSmartPointer<ObjectTypeInfo> targetTypeinfo = nullptr;
			PropertyTypeInfo                propertyTypeInfo{};

			// Copy in case the initial value has to be casted/coerced into the property's type
			Variable initialPropertyValue = initialValue;

			if (!GetPropertyInfo(type, propertyName.c_str(), targetTypeinfo, propertyTypeInfo)) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "%s does not have a property named %s, property skipped", type->GetName(), propertyName.c_str());
				continue;
			}

			if (propertyTypeInfo.permissions == PropertyTypeInfo::Permissions::kReadOnly) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "Property %s on object %s is read-only, property skipped", propertyName.c_str(), type->GetName());
				continue;
			}

			bool typesCompatible = true;

			// Type check similar to other type checks in different vfuncs:
			/*
			 * Identical Types -> Always true
			 * Literals (floats, bools, etc.) -> Not compatible (although casting will coerce it, not the case here)
			 * Objects -> Determined by `CastObject` if castable
			 * Arrays -> Always false, different arrays can't be casted/coerced as typical in other lanugages (mainly JVM)
			 */
			if (propertyTypeInfo.type != initialPropertyValue.GetType()) {
				bool isPropertyTypeObject = propertyTypeInfo.type.IsObject();
				bool isInitialValueObject = initialPropertyValue.IsObject();
				if (!isPropertyTypeObject || !isInitialValueObject) {
					typesCompatible = false;
				} else {
					// Attempt cast
					BSTSmartPointer<Object> castResult = nullptr;
					auto                    propertyType = BSTSmartPointer(propertyTypeInfo.type.GetTypeInfo());
					const bool              castable = CastObject(initialPropertyValue.GetObject(), propertyType, castResult);
					if (castable) {
						initialPropertyValue.SetObject(castResult, propertyType->GetRawType());
					}
					typesCompatible = castable;
				}
			}

			if (!typesCompatible) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "The type of property %s on object %s does not match the passed-in type at creation, property skipped.", propertyName.c_str(), type->GetName());
				continue;
			}

			if (propertyTypeInfo.autoVarIndex == -1) {
				BSScrapArray<Variable> setterArgs;
				setterArgs.push_back(initialPropertyValue);
				auto query = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kSetter, type, propertyName, self, setterArgs));

				BSTSmartPointer<IStackCallbackFunctor> noCallback = nullptr;
				BSTSmartPointer<Stack>                 stack;
				CreateStack(Stack::StackType::kPropertyInitialize, noCallback, stack);

				bool queued = stack != nullptr && QueueFunctionCall(stack, query);

				if (!queued) {
					FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call the setter for property %s on object %s due to stack creation failure or queue full, property skipped.",
						propertyName.c_str(), type->name.c_str());
					CleanupStack(stack);
				} else {
					// Call succeeded, but prop still pending initialization
					a_objPtr->remainingPropsToInit += 1;
				}
			} else {
				if (!a_objPtr->valid) {
					FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Cannot set property %s on object %s because the object is flagged as invalid, property skipped.",
						propertyName.c_str(), type->name.c_str());
				} else {
					a_objPtr->variables[propertyTypeInfo.autoVarIndex] = initialPropertyValue;
				}
			}
		}

		if (a_arg3) {
			a_objPtr->remainingPropsToInit -= 1;
		}

		if (a_objPtr->remainingPropsToInit == 0) {
			DispatchObjectInit(a_objPtr);
		}

		return true;
	}
}