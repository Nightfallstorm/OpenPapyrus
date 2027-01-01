#include "VMInterface.h"

#include "engine/Stack/Memory/SlabMemoryPagePolicy.h"
#include "engine/VM/OpenVM.h"

namespace
{
	bool VTablePatched = false;
	/**
	 * `IVirtualMachine` has two VR functions not present in non-VR runtimes
	 * `VRInterface` is constructed under the full VR layout, so this functions only
	 * modifies it to fit non-VR layouts
	 *
	 * NOTE: Do *NOT* directly call into the VMInterface VTable. The compile-time vfunc WILL be incorrect
	 * due to the forced runtime shift. The VTable is presented for the outside game to call into, never Open Papyrus
	 */
	void patchIVirtualMachineVTable(Engine::BSScript::Internal::VMInterface* a_interface)
	{
		if (REL::Module::IsVR() || VTablePatched) {
			return; // Nothing to do
		}

		VTablePatched = true;

		// First member in the layout is the VTABLE for the IVirtualMachine
		auto IVirtualMachineVTABLE = (std::uintptr_t) *reinterpret_cast<void**>(a_interface);

		// Perform two raw moves: `ForEachBoundObject` -> `ForEachBoundObjectVR` slot, then all functions from `FindBoundObject` onwards shifts down by two
		auto ForEachBoundObjectVRSlot = reinterpret_cast<void*>(IVirtualMachineVTABLE + 0x1B * sizeof(void*));
		auto ForEachBoundObjectSlot = reinterpret_cast<void*>(IVirtualMachineVTABLE + 0x1C * sizeof(void*));
		auto FindBoundObjectSlot = reinterpret_cast<void*>(IVirtualMachineVTABLE + 0x1E * sizeof(void*));

		// The vtable is in `.rdata`, which is read-only. Everything from the `ForEachBoundObjectVR` slot (0x1B) to the last slot (0x37) is modified
		constexpr std::size_t kFirstSlot = 0x1B;
		constexpr std::size_t kLastSlot = 0x37;
		const auto            patchedSize = (kLastSlot - kFirstSlot + 1) * sizeof(void*);

		DWORD oldProtection = 0;
		if (!VirtualProtect(ForEachBoundObjectVRSlot, patchedSize, PAGE_READWRITE, &oldProtection)) {
			SKSE::stl::report_and_fail("[OpenPapyrus] Failed to make the VM interface vtable writable. The VM cannot be aligned to this Skyrim version");
		}

		std::memmove(ForEachBoundObjectVRSlot, ForEachBoundObjectSlot, sizeof(void*));
		std::memmove(ForEachBoundObjectSlot, FindBoundObjectSlot, 0x1A * sizeof(void*));

		DWORD unused = 0;
		VirtualProtect(ForEachBoundObjectVRSlot, patchedSize, oldProtection, &unused);
		logger::info("VMInterface table patched for non-VR layout!");
	}
}

namespace Engine::BSScript::Internal
{
	VMInterface::VMInterface(ErrorLogger* a_errorLogger, IMemoryPagePolicy* a_memoryPagePolicy, IObjectHandlePolicy* a_handlePolicy, ObjectBindPolicy* a_objectBindPolicy,
		IFreezeQuery* a_freezeQuery, IStackCallbackSaveInterface* a_stackCallbackSaveInterface, IProfilePolicy* a_profilePolicy, ISavePatcherInterface* a_savePatcherInterface) :
		errorLogger(a_errorLogger), memoryPagePolicy(a_memoryPagePolicy), handlePolicy(a_handlePolicy), objectBindPolicy(a_objectBindPolicy), freezeQuery(a_freezeQuery),
		stackCallbackSaveInterface(a_stackCallbackSaveInterface), profilePolicy(a_profilePolicy), savePatcherInterface(a_savePatcherInterface), linker(LinkerProcessor(errorLogger, &objectTypeMap)), STUB_funcMsgQueue(&STUB_funcMsgPool)
	{
		// Potential overkill, but clearing all lists/maps/etc. just in case
		{
			objectTypeMap.clear();
			typeIDToObjectType.clear();
			objectTypeToTypeID.clear();
			typesToUnload.clear();
			STUB_overflowFuncMsgs.clear();
			STUB_vmTasks.clear();
			overflowSuspendArray1.clear();
			overflowSuspendArray2.clear();
			allRunningStacks.clear();
			objectsAwaitingReset.clear();
			objectTable.clear();
			arrayTable.clear();
			objectsAwaitingCleanup.clear();
			waitingLatentReturns.clear();
			attachedScripts.clear();
			arrays.clear();
			queuedUnbinds.clear();
			sinks.clear();
		}

		STUB_uiWaitingFunctionMessages = 0;
		overstressed = false;
		initialized = false;
		nextObjectToClean = 0;
		nextArrayToClean = 0;
		scriptCount = 0;
		arrayCount = 0;

		stacksToResume = &suspendQueue1;
		stacksToResumeOverflow = &overflowSuspendArray1;
		stacksToSuspend = &suspendQueue2;
		stacksToSuspendOverflow = &overflowSuspendArray2;

		writableStringTable.indexSize = StringIndexSize::kLarge;  // Table fully 0-initialized, outside of this

		objectBindPolicy->vm = reinterpret_cast<RE::BSScript::IVirtualMachine*>(this);
		objectBindPolicy->bindInterface = static_cast<IVMObjectBindInterface*>(this);
		initialized = true;
		linker.stubVM = this;

		// DIVERGENCE: The vanilla memory policy, with vanilla INI options, hands out small pages for each frame, causing N stackframes to be N pages in most cases. This
		// causes longer search times for simple local variable access
		// The new slab policy favors CPU time (minimal page creation/destruction/searching, minimal heap access) at the cost of memory (large pages upfront). Even in extreme, extreme cases, stackframe page allocation
		// should only be a couple MBs which, while memory inefficient, is sufficiently small enough to be worth having for the performance benefits
		memoryPagePolicy = &SlabMemoryPagePolicy::GetSingleton();
		patchIVirtualMachineVTable(this);
	}

	void VMInterface::SetLinkedCallback(ILoader* a_callback)
	{
		OpenVM::GetSingleton()->SetLinkedCallback(a_callback);
	}

	void VMInterface::TraceStack(const char* a_str, VMStackID a_stackID, Severity a_severity)
	{
		OpenVM::GetSingleton()->TraceStack(a_str, a_stackID, a_severity);
	}

	void VMInterface::FormatAndPostMessage(const char* a_message, Severity a_severity)
	{
		OpenVM::GetSingleton()->FormatAndPostMessage(a_message, a_severity);
	}

	void VMInterface::Update(float a_budget)
	{
#ifndef NDEBUG
		DebugChecks();
#endif

		OpenVM::GetSingleton()->Update(a_budget);
	}

	void VMInterface::UpdateTasklets([[maybe_unused]] float a_budget)
	{
		// No-op. OpenVM manages its own work tasks independently of Skyrim
	}

	void VMInterface::SetOverstressed(bool a_set)
	{
		OpenVM::GetSingleton()->SetOverstressed(a_set);
	}

	bool VMInterface::IsCompletelyFrozen() const
	{
		return OpenVM::GetSingleton()->IsCompletelyFrozen();
	}

	bool VMInterface::RegisterObjectType(VMTypeID a_typeID, const char* a_className)
	{
		return OpenVM::GetSingleton()->RegisterObjectType(a_typeID, a_className);
	}

	bool VMInterface::GetScriptObjectType1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		return OpenVM::GetSingleton()->GetScriptObjectType1(a_className, a_outTypeInfoPtr);
	}

	bool VMInterface::GetScriptObjectType2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		return OpenVM::GetSingleton()->GetScriptObjectType2(a_typeID, a_outTypeInfoPtr);
	}

	bool VMInterface::GetScriptObjectTypeNoLoad1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		return OpenVM::GetSingleton()->GetScriptObjectTypeNoLoad1(a_className, a_outTypeInfoPtr);
	}

	bool VMInterface::GetScriptObjectTypeNoLoad2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		return OpenVM::GetSingleton()->GetScriptObjectTypeNoLoad2(a_typeID, a_outTypeInfoPtr);
	}

	bool VMInterface::GetTypeIDForScriptObject(const BSFixedString& a_className, VMTypeID& a_outTypeID) const
	{
		return OpenVM::GetSingleton()->GetTypeIDForScriptObject(a_className, a_outTypeID);
	}

	void VMInterface::GetScriptObjectsWithATypeID(BSScrapArray<BSFixedString>& a_classes) const
	{
		OpenVM::GetSingleton()->GetScriptObjectsWithATypeID(a_classes);
	}

	bool VMInterface::GetParentNativeType(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		return OpenVM::GetSingleton()->GetParentNativeType(a_className, a_outTypeInfoPtr);
	}

	bool VMInterface::TypeIsValid(const BSFixedString& a_className)
	{
		return OpenVM::GetSingleton()->TypeIsValid(a_className);
	}

	bool VMInterface::ReloadType(const char* a_className)
	{
		return OpenVM::GetSingleton()->ReloadType(a_className);
	}

	void VMInterface::TasksToJobs([[maybe_unused]] BSJobs::JobList& a_jobList)
	{
		// No-op. OpenVM manages its own work tasks independently of Skyrim
	}

	void VMInterface::CalculateFullReloadList(BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_reloadList) const
	{
		OpenVM::GetSingleton()->CalculateFullReloadList(a_changedClasses, a_reloadList);
	}

	bool VMInterface::CreateObject1(const BSFixedString& a_className, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, BSTSmartPointer<Object>& a_result)
	{
		return OpenVM::GetSingleton()->CreateObject1(a_className, a_propertyMap, a_result);
	}

	bool VMInterface::CreateObject2(const BSFixedString& a_className, BSTSmartPointer<Object>& a_result)
	{
		return OpenVM::GetSingleton()->CreateObject2(a_className, a_result);
	}

	bool VMInterface::CreateArray1(const TypeInfo& a_arrayTypeInfo, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		return OpenVM::GetSingleton()->CreateArray1(a_arrayTypeInfo, a_size, a_arrayPtr);
	}

	bool VMInterface::CreateArray2(TypeInfo::RawType a_elementTypeID, const BSFixedString& a_className, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		return OpenVM::GetSingleton()->CreateArray2(a_elementTypeID, a_className, a_size, a_arrayPtr);
	}

	bool VMInterface::BindNativeMethod(IFunction* a_nativeFunc)
	{
		return OpenVM::GetSingleton()->BindNativeMethod(a_nativeFunc);
	}

	void VMInterface::SetCallableFromTasklets1(const char* a_className, const char* a_stateName, const char* a_fnName, bool a_callable)
	{
		OpenVM::GetSingleton()->SetCallableFromTasklets1(a_className, a_stateName, a_fnName, a_callable);
	}

	void VMInterface::SetCallableFromTasklets2(const char* a_className, const char* a_fnName, bool a_callable)
	{
		OpenVM::GetSingleton()->SetCallableFromTasklets2(a_className, a_fnName, a_callable);
	}

	void VMInterface::ForEachBoundObjectVR(VMHandle a_handle, std::function<RE::BSContainer::ForEachResult(RE::BSScript::Object*, bool)> a_functor)
	{
		OpenVM::GetSingleton()->ForEachBoundObjectVR(a_handle, std::move(a_functor));
	}

	void VMInterface::ForEachBoundObject(VMHandle a_handle, IForEachScriptObjectFunctor* a_functor)
	{
		OpenVM::GetSingleton()->ForEachBoundObject(a_handle, a_functor);
	}

	bool VMInterface::ObjectHasMemberMethod(Object* a_object, const BSFixedString& a_fnName)
	{
		return OpenVM::GetSingleton()->ObjectHasMemberMethod(a_object, a_fnName);
	}

	bool VMInterface::FindBoundObject(VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result) const
	{
		return OpenVM::GetSingleton()->FindBoundObject(a_handle, a_className, a_result);
	}

	void VMInterface::MoveBoundObjects(VMHandle a_from, VMHandle a_to)
	{
		OpenVM::GetSingleton()->MoveBoundObjects(a_from, a_to);
	}

	void VMInterface::ResetAllBoundObjects(VMHandle a_handle)
	{
		OpenVM::GetSingleton()->ResetAllBoundObjects(a_handle);
	}

	bool VMInterface::CastObject(const BSTSmartPointer<Object>& a_fromObjPtr, const BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_toTypeInfoPtr, BSTSmartPointer<Object>& a_toObjPtr)
	{
		return OpenVM::GetSingleton()->CastObject(a_fromObjPtr, a_toTypeInfoPtr, a_toObjPtr);
	}

	bool VMInterface::SetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, Variable& a_setVal)
	{
		return OpenVM::GetSingleton()->SetPropertyValue(a_obj, a_propertyName, a_setVal);
	}

	bool VMInterface::GetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, BSTSmartPointer<IStackCallbackFunctor>& a_callback)
	{
		return OpenVM::GetSingleton()->GetPropertyValue(a_obj, a_propertyName, a_callback);
	}

	bool VMInterface::GetVariableValue1(const BSTSmartPointer<Object>& a_obj, std::uint32_t a_index, Variable& a_out) const
	{
		return OpenVM::GetSingleton()->GetVariableValue1(a_obj, a_index, a_out);
	}

	bool VMInterface::GetVariableValue2(VMHandle a_handle, const BSFixedString& a_className, std::int32_t a_variableIndex, Variable& a_out) const
	{
		return OpenVM::GetSingleton()->GetVariableValue2(a_handle, a_className, a_variableIndex, a_out);
	}

	void VMInterface::SendEvent(VMHandle a_handle, const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		OpenVM::GetSingleton()->SendEvent(a_handle, a_eventName, a_args);
	}

	void VMInterface::SendEventAll(const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		OpenVM::GetSingleton()->SendEventAll(a_eventName, a_args);
	}

	bool VMInterface::DispatchStaticCall(const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		return OpenVM::GetSingleton()->DispatchStaticCall(a_className, a_fnName, a_args, a_result);
	}

	bool VMInterface::DispatchMethodCall1(BSTSmartPointer<Object>& a_obj, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		return OpenVM::GetSingleton()->DispatchMethodCall1(a_obj, a_fnName, a_args, a_result);
	}

	bool VMInterface::DispatchMethodCall2(VMHandle a_handle, const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		return OpenVM::GetSingleton()->DispatchMethodCall2(a_handle, a_className, a_fnName, a_args, a_result);
	}

	bool VMInterface::DispatchUnboundMethodCall(VMHandle a_handle, void* unk, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		return OpenVM::GetSingleton()->DispatchUnboundMethodCall(a_handle, unk, a_fnName, a_args, a_result);
	}

	bool VMInterface::IsWaitingOnLatent(VMStackID a_stackID) const
	{
		return OpenVM::GetSingleton()->IsWaitingOnLatent(a_stackID);
	}

	void VMInterface::ReturnFromLatent(VMStackID a_stackID, const Variable& a_val)
	{
		OpenVM::GetSingleton()->ReturnFromLatent(a_stackID, a_val);
	}

	ErrorLogger* VMInterface::GetErrorLogger()
	{
		return OpenVM::GetSingleton()->GetErrorLogger();
	}

	IObjectHandlePolicy* VMInterface::GetObjectHandlePolicy1()
	{
		return OpenVM::GetSingleton()->GetObjectHandlePolicy1();
	}

	IObjectHandlePolicy* VMInterface::GetObjectHandlePolicy2() const
	{
		return OpenVM::GetSingleton()->GetObjectHandlePolicy2();
	}

	ObjectBindPolicy* VMInterface::GetObjectBindPolicy1()
	{
		return OpenVM::GetSingleton()->GetObjectBindPolicy1();
	}

	ObjectBindPolicy* VMInterface::GetObjectBindPolicy2() const
	{
		return OpenVM::GetSingleton()->GetObjectBindPolicy2();
	}

	ISavePatcherInterface* VMInterface::GetSavePatcherInterface()
	{
		return OpenVM::GetSingleton()->GetSavePatcherInterface();
	}

	void VMInterface::RegisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		OpenVM::GetSingleton()->RegisterForLogEvent(logEventSink);
	}

	void VMInterface::UnregisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		OpenVM::GetSingleton()->UnregisterForLogEvent(logEventSink);
	}

	void VMInterface::RegisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		OpenVM::GetSingleton()->RegisterForStatsEvent(statsEventSink);
	}

	void VMInterface::UnregisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		OpenVM::GetSingleton()->UnregisterForStatsEvent(statsEventSink);
	}

	VMHandle VMInterface::GetBoundHandle(const BSTSmartPointer<Object>& a_objPtr) const
	{
		return OpenVM::GetSingleton()->GetBoundHandle(a_objPtr);
	}

	bool VMInterface::TypeCanBeBound(const BSFixedString& a_className, VMHandle a_handle)
	{
		return OpenVM::GetSingleton()->TypeCanBeBound(a_className, a_handle);
	}

	void VMInterface::BindObject(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		OpenVM::GetSingleton()->BindObject(a_objPtr, a_handle, a_diskLoaded);
	}

	void VMInterface::HandleLoadedBinding(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		OpenVM::GetSingleton()->HandleLoadedBinding(a_objPtr, a_handle, a_diskLoaded);
	}

	void VMInterface::RemoveAllBoundObjects(VMHandle a_handle)
	{
		OpenVM::GetSingleton()->RemoveAllBoundObjects(a_handle);
	}

	void VMInterface::RemoveAllDiskLoadedBoundObjects(VMHandle a_handle)
	{
		OpenVM::GetSingleton()->RemoveAllDiskLoadedBoundObjects(a_handle);
	}

	void VMInterface::HandleCObjectDeletion(VMHandle a_handle)
	{
		OpenVM::GetSingleton()->HandleCObjectDeletion(a_handle);
	}

	void VMInterface::UnbindObject(const BSTSmartPointer<Object>& a_objPtr)
	{
		OpenVM::GetSingleton()->UnbindObject(a_objPtr);
	}

	bool VMInterface::CreateObjectWithProperties(const BSFixedString& a_className, std::uint32_t a_numProperties, BSTSmartPointer<Object>& a_objPtr)
	{
		return OpenVM::GetSingleton()->CreateObjectWithProperties(a_className, a_numProperties, a_objPtr);
	}

	bool VMInterface::InitObjectProperties(BSTSmartPointer<Object>& a_objPtr, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, std::uint32_t a_numExtraDecrements)
	{
		return OpenVM::GetSingleton()->InitObjectProperties(a_objPtr, a_propertyMap, a_numExtraDecrements);
	}

	bool VMInterface::SaveGame(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool a_bForceResetState)
	{
		return OpenVM::GetSingleton()->SaveGame(a_wrapper, a_handle, a_bForceResetState);
	}

	bool VMInterface::LoadGame(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool* a_loadOk, bool* a_saveInvalid)
	{
		return OpenVM::GetSingleton()->LoadGame(a_wrapper, a_handle, a_loadOk, a_saveInvalid);
	}

	void VMInterface::MarkSaveInvalid(BSStorage* a_storage)
	{
		OpenVM::GetSingleton()->MarkSaveInvalid(a_storage);
	}

	std::uint16_t VMInterface::GetSaveGameVersion()
	{
		return OpenVM::GetSingleton()->GetSaveGameVersion();
	}

	void VMInterface::CleanupSave()
	{
		OpenVM::GetSingleton()->CleanupSave();
	}

	void VMInterface::CleanupObjects()
	{
		OpenVM::GetSingleton()->CleanupObjects();
	}

	void VMInterface::DropAllRunningData()
	{
		OpenVM::GetSingleton()->DropAllRunningData();
	}

	std::uint64_t VMInterface::GetObjectSaveID(Object* a_obj)
	{
		return OpenVM::GetSingleton()->GetObjectSaveID(a_obj);
	}

	void VMInterface::Unk_09()
	{
		OpenVM::GetSingleton()->Unk_09();
	}

	bool VMInterface::GetSavedObject(VMHandle a_handle, BSTSmartPointer<Object>& a_out)
	{
		return OpenVM::GetSingleton()->GetSavedObject(a_handle, a_out);
	}

	std::uint64_t VMInterface::GetArraySaveID(Array* a_array)
	{
		return OpenVM::GetSingleton()->GetArraySaveID(a_array);
	}

	void VMInterface::Unk_0C()
	{
		OpenVM::GetSingleton()->Unk_0C();
	}

	bool VMInterface::GetSavedArray(VMHandle a_handle, BSTSmartPointer<Array>& a_out)
	{
		return OpenVM::GetSingleton()->GetSavedArray(a_handle, a_out);
	}

	bool VMInterface::ReadVMHandle(LoadStorageWrapper* a_wrapper, VMHandle& a_outHandle)
	{
		return OpenVM::GetSingleton()->ReadVMHandle(a_wrapper, a_outHandle);
	}

	bool VMInterface::GetStackByID(VMStackID a_stackID, BSTSmartPointer<Stack>& a_out)
	{
		return OpenVM::GetSingleton()->GetStackByID(a_stackID, a_out);
	}

	WritableStringTable* VMInterface::GetWritableStringTable()
	{
		return OpenVM::GetSingleton()->GetWritableStringTable();
	}

	const WritableStringTable* VMInterface::GetWritableStringTable2()
	{
		return OpenVM::GetSingleton()->GetWritableStringTable2();
	}

	ReadableStringTable* VMInterface::GetReadableStringTable()
	{
		return OpenVM::GetSingleton()->GetReadableStringTable();
	}

	WritableTypeTable* VMInterface::GetWritableTypeTable()
	{
		return OpenVM::GetSingleton()->GetWritableTypeTable();
	}

	const WritableTypeTable* VMInterface::GetWritableTypeTable2()
	{
		return OpenVM::GetSingleton()->GetWritableTypeTable2();
	}

	ReadableTypeTable* VMInterface::GetReadableTypeTable()
	{
		return OpenVM::GetSingleton()->GetReadableTypeTable();
	}

	bool VMInterface::CreateEmptyTasklet(Stack* a_stack, BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_outTasklet)
	{
		return OpenVM::GetSingleton()->CreateEmptyTasklet(a_stack, a_outTasklet);
	}

	void VMInterface::DumpRunningStacksToLog()
	{
		OpenVM::GetSingleton()->DumpRunningStacksToLog();
	}

	RE::BSScript::Internal::VirtualMachine* VMInterface::AsVanillaVM()
	{
		return reinterpret_cast<RE::BSScript::Internal::VirtualMachine*>(this);
	}

#ifndef NDEBUG
	void VMInterface::DebugChecks()
	{
		// Every `STUB_` member is unused, they must never hold data. Locks are OK, a mod can take a lock to read the empty STUBs, but never to write
		const auto fail = [](std::string_view a_member) {
			SKSE::stl::report_and_fail(std::format("[OpenPapyrus] VMInterface member {} is marked STUB_ (unused), but holds data", a_member));
		};

		if (!STUB_overflowFuncMsgs.empty()) {
			fail("STUB_overflowFuncMsgs");
		}

		if (!STUB_vmTasks.empty()) {
			fail("STUB_vmTasks");
		}

		if (STUB_uiWaitingFunctionMessages != 0) {
			fail("STUB_uiWaitingFunctionMessages");
		}

		{
			auto queued = STUB_funcMsgQueue.Locked();
			if (queued.begin() != queued.end()) {
				fail("STUB_funcMsgQueue");
			}
		}

		// Every slot must still be on the free list, any allocated one is data
		std::size_t freeSlots = 0;
		for (const auto* node = STUB_funcMsgPool.free; node != nullptr && freeSlots <= std::size(STUB_funcMsgPool.elems); node = node->next) {
			++freeSlots;
		}

		if (freeSlots != std::size(STUB_funcMsgPool.elems)) {
			fail("STUB_funcMsgPool");
		}
	}
#endif
}
