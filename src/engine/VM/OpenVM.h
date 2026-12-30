#pragma once
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field"

#include "../BSScript/Internal/CodeTasklet.h"
#include "../Stub.h"
#include "../Tasklet/TaskletUpdateWindow.h"
#include "RE/C/CodeTasklet.h"
#include "RE/V/VirtualMachine.h"
#include "engine/BSScript/IVirtualMachine.h"
#include "engine/BSScript/LinkerProcessor.h"
#include "engine/Compatibility/CompatibilityHelper.h"
#include "engine/Stack/Suspension/SuspendedStackManager.h"
#include "engine/Tasklet/TaskletManager.h"

#include <unordered_set>

namespace Engine::BSScript::Internal
{
	class VMInterface;
	using namespace RE;
	using namespace RE::BSScript;
	using namespace RE::BSScript::Internal;

	using Severity = ErrorLogger::Severity;

	class OpenVM
	{
	public:
		struct QueuedUnbindRefs
		{
		public:
			// members
			BSTSmartPointer<Object> obj;       // 00
			std::uint32_t           refCount;  // 08
		};

		static_assert(sizeof(QueuedUnbindRefs) == 0x10);

		enum class FreezeState
		{
			kNotFrozen = 0,
			kFreezing,
			kFrozen
		};

		enum class FunctionCallStatus
		{
			kRunning = 0,   // Call in new function without issue, setup for new function
			kComplete = 1,  // Call finished, whether success or failure. Setup return value and resume inside original function
			kStalled = 2    // Call stalled (TODO: Or call in progress for latent functions?), stop processing until further notice
		};

		static OpenVM* GetSingleton();

		static void CreateSingleton(VMInterface* a_interface);

		explicit OpenVM(VMInterface* a_interface);

		~OpenVM();

		// IVirtualMachine VFuncs
		void SetLinkedCallback(ILoader* a_callback);

		void TraceStack(const char* a_str, VMStackID a_stackID, ErrorLogger::Severity a_severity);

		void FormatAndPostMessage(const char* a_message, ErrorLogger::Severity a_severity);

		void Update(float a_budget);

		void UpdateTasklets(float a_budget);

		void SetOverstressed(bool a_set);

		bool IsCompletelyFrozen() const;

		bool RegisterObjectType(VMTypeID a_typeID, const char* a_className);

		bool GetScriptObjectType1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr);

		bool GetScriptObjectType2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr);

		bool GetScriptObjectTypeNoLoad1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const;

		bool GetScriptObjectTypeNoLoad2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const;

		bool GetTypeIDForScriptObject(const BSFixedString& a_className, VMTypeID& a_outTypeID) const;

		void GetScriptObjectsWithATypeID(BSScrapArray<BSFixedString>& a_classes) const;

		bool GetParentNativeType(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr);

		bool TypeIsValid(const BSFixedString& a_className);

		bool ReloadType(const char* a_className);

		void TasksToJobs(BSJobs::JobList& a_jobList);

		void CalculateFullReloadList(BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_reloadList) const;

		bool CreateObject1(const BSFixedString& a_className, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, BSTSmartPointer<Object>& a_result);

		bool CreateObject2(const BSFixedString& a_className, BSTSmartPointer<Object>& a_result);

		bool CreateArray1(const TypeInfo& a_arrayTypeInfo, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr);

		bool CreateArray2(TypeInfo::RawType a_elementTypeID, const BSFixedString& a_className, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr);

		bool BindNativeMethod(IFunction* a_nativeFunc);

		void SetCallableFromTasklets1(const char* a_className, const char* a_stateName, const char* a_fnName, bool a_callable);

		void SetCallableFromTasklets2(const char* a_className, const char* a_fnName, bool a_callable);

		void ForEachBoundObjectVR(VMHandle a_handle, std::function<RE::BSContainer::ForEachResult(RE::BSScript::Object*, bool)> a_functor);

		void ForEachBoundObject(VMHandle a_handle, IForEachScriptObjectFunctor* a_functor);

		bool ObjectHasMemberMethod(Object* a_object, const BSFixedString& a_fnName);

		bool FindBoundObject(VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result) const;

		void MoveBoundObjects(VMHandle a_from, VMHandle a_to);

		void ResetAllBoundObjects(VMHandle a_handle);

		bool CastObject(const BSTSmartPointer<Object>& a_fromObjPtr, const BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_toTypeInfoPtr, BSTSmartPointer<Object>& a_toObjPtr);

		bool SetPropertyValue([[maybe_unused]] BSTSmartPointer<Object>& a_obj, [[maybe_unused]] const char* a_propertyName, [[maybe_unused]] Variable& a_setVal);

		bool GetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, BSTSmartPointer<IStackCallbackFunctor>& a_callback);

		bool GetVariableValue1(const BSTSmartPointer<Object>& a_obj, std::uint32_t a_index, Variable& a_out) const;

		bool GetVariableValue2(VMHandle a_handle, const BSFixedString& a_className, std::int32_t a_variableIndex, Variable& a_out) const;

		void SendEvent(VMHandle a_handle, const BSFixedString& a_eventName, IFunctionArguments* a_args);

		void SendEventAll(const BSFixedString& a_eventName, IFunctionArguments* a_args);

		bool DispatchStaticCall(const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result);

		bool DispatchMethodCall1(BSTSmartPointer<Object>& a_obj, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result);

		bool DispatchMethodCall2(VMHandle a_handle, const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result);

		// TODO: Args need reversing
		bool DispatchUnboundMethodCall(VMHandle a_handle, void* unk, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result);

		bool IsWaitingOnLatent(VMStackID a_stackID) const;

		void ReturnFromLatent(VMStackID a_stackID, const Variable& a_val);

		ErrorLogger* GetErrorLogger();

		IObjectHandlePolicy* GetObjectHandlePolicy1();

		IObjectHandlePolicy* GetObjectHandlePolicy2() const;

		ObjectBindPolicy* GetObjectBindPolicy1();

		ObjectBindPolicy* GetObjectBindPolicy2() const;

		ISavePatcherInterface* GetSavePatcherInterface();

		void RegisterForLogEvent(BSTEventSink<LogEvent>* logEventSink);

		void UnregisterForLogEvent(BSTEventSink<LogEvent>* logEventSink);

		void RegisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink);

		void UnregisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink);

		// IVMObjectBindInterface VFuncs
		VMHandle GetBoundHandle(const BSTSmartPointer<Object>& a_objPtr) const;

		bool TypeCanBeBound(const BSFixedString& a_className, VMHandle a_handle);

		void BindObject(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded);

		void HandleLoadedBinding(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded);

		void RemoveAllBoundObjects(VMHandle a_handle);

		void RemoveAllDiskLoadedBoundObjects(VMHandle a_handle);

		void HandleCObjectDeletion(VMHandle a_handle);

		void UnbindObject([[maybe_unused]] const BSTSmartPointer<Object>& a_objPtr);

		bool CreateObjectWithProperties(const BSFixedString& a_className, std::uint32_t a_numProperties, BSTSmartPointer<Object>& a_objPtr);

		bool InitObjectProperties(BSTSmartPointer<Object>& a_objPtr, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, std::uint32_t a_numExtraDecrements);

		// IVMSaveLoadInterface
		bool SaveGame(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool a_bForceResetState);

		bool LoadGame(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool* a_loadOk, bool* a_saveInvalid);

		void MarkSaveInvalid(BSStorage* a_storage);

		std::uint16_t GetSaveGameVersion();

		void CleanupSave();

		void CleanupObjects();

		void DropAllRunningData();

		// TODO: not a VMHandle: this is the Object's address, an opaque key that links references inside one save file
		std::uint64_t GetObjectSaveID(Object* a_obj);

		void Unk_09(void);

		bool GetSavedObject(VMHandle a_handle, BSTSmartPointer<Object>& a_out);

		std::uint64_t GetArraySaveID(Array* a_array);

		void Unk_0C(void);

		bool GetSavedArray(VMHandle a_handle, BSTSmartPointer<Array>& a_out);

		bool ReadVMHandle(LoadStorageWrapper* a_wrapper, VMHandle& a_outHandle);

		bool GetStackByID(VMStackID a_stackID, BSTSmartPointer<Stack>& a_out);

		WritableStringTable* GetWritableStringTable();

		const WritableStringTable* GetWritableStringTable2();

		ReadableStringTable* GetReadableStringTable();

		WritableTypeTable* GetWritableTypeTable();

		const WritableTypeTable* GetWritableTypeTable2();

		ReadableTypeTable* GetReadableTypeTable();

		bool CreateEmptyTasklet(Stack* a_stack, BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_outTasklet);

		// IVMDebugInterface
		void DumpRunningStacksToLog();

		// Address sits far outside other VM functions, unsure where exactly it would be in the original code
		void PushTask(CodeTasklet* a_tasklet);  // 0x12741D0

		bool QueueFunctionCall(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query);  // 0x1261130

		void QueueReturn(const BSTSmartPointer<Stack>& a_stack);  // 0x1261350

		void FreezeStack(const BSTSmartPointer<Stack>& a_stack);  // 0x1261600

		void SetWaitingForLatent(VMStackID a_stackID);  // 0x1261720

		bool StartScriptExecution(const BSTSmartPointer<Stack>& a_stack);  // 0x1261B90

		FunctionCallStatus AttemptFunctionCall(BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query, bool a_callingFromTasklets);  // 0x1261CB0

		bool AttemptFunctionReturn(const BSTSmartPointer<Stack>& a_stack, bool a_frameCompleted, bool a_callingFromTasklets, bool a_wakeWaiters = true);  // 0x1262760

		// ----------------------------------------- New methods ---------------------------------------------- //
		void AttemptStackResume(SuspendedStack& a_suspendedStack, bool a_callingFromTasklets);
		void PrepareForSave();

		// Update window (see TaskletUpdateWindow.h)
		bool          IsUpdateWindowOpen() const noexcept { return updateRequests.load(std::memory_order_relaxed) != UpdateWindow::Closed(); }
		bool          RunNativeOnUpdateThread(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFunction>& a_function, IFunction::CallResult& a_resultOut);  // Tasklet worker side
		void          ProcessUpdateWindow(float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart);
		std::uint32_t ServeUpdateRequests(UpdateWindow::Request* a_list);
		void          OpenUpdateWindow();
		void          CloseUpdateWindow();
		// ---------------------------------------------------------------------------------------------------- //

		// DIVERGENCE: Stack creation is publicly accessible for Papyrus API
		void CreateStack(Stack::StackType a_type, BSTSmartPointer<IStackCallbackFunctor>& a_callbackFunctor, BSTSmartPointer<Stack>& a_outStack);  // 0x12641F0
		void CleanupStack(const BSTSmartPointer<Stack>& a_stack);                                                                                  // 0x12646F0

	private:
		void ProcessResetQueue(float a_budget);  // 0x1262BD0

		// DIVERGENCE: Takes the start and the total budget of the owning Update, the update window serving phase at its end measures against them
		void ProcessMessageQueue(float a_budgetMS, float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart, uint32_t& a_outRunningStacksCount, uint32_t& a_outFunctionMsgCount);  // 0x1262EE0

		void ProcessResumeQueue(float a_budgetMS, uint32_t& a_suspendedStacksCount);  // 0x1263160

		void ProcessArrayCleanup(float a_budgetMS);  // 0x1263840

		void ProcessObjectCleanup(float a_budgetMS, uint32_t& a_outDetachObjectCount);  // 0x1263940

		bool GetObjectTypeInfoNoLock(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfo) const;  // N/A (manual helper)

		bool GetOrLoadObjectTypeInfoNoLock(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfo);  // 0x1263B30 (medium)

		bool AttemptObjectReset(BSTSmartPointer<Object>& a_object);  // 0x1263C70

		bool AttemptStackThaw(const BSTSmartPointer<Stack>& a_frozenStack);  // 0x1263DD0

		// DIVERGENCE: New details parameter for the suspended stack manager
		void SuspendStack(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query, const SuspendedStackManager::SuspendDetails& a_details);  // 0x1263EE0

		bool PopNextStackToResume(SuspendedStack& a_suspendedStack) const;  // 0x12640C0

		void CreateStackImpl(VMStackID a_stackID, Stack::StackType a_type, BSTSmartPointer<IStackCallbackFunctor>& a_callbackFunctor, BSTSmartPointer<Stack>& a_outStack);  // 0x12643D0

		void DispatchObjectInit(const BSTSmartPointer<Object>& a_object);  // 0x12648F0

		bool CreateArrayNoLock(TypeInfo a_elementType, uint32_t a_size, BSTSmartPointer<Array>& a_outArray);  // 0x1264EB0

		bool AllStacksFrozen() const;  // 0x1264FD0

		bool PopNextFunctionMessage(FunctionMessage& a_functionMessage);  // 0x1265170

		bool FindBoundObjectNoLock(VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result, bool requireExactMatch) const;  // 0x1265260

		bool DispatchPropertyCall(bool a_isGetter, BSTSmartPointer<Object>& a_obj, const BSFixedString& a_propertyName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_callback);  // 0x12654E0

		// TODO: Integrate into CLIB
		static bool GetMemberMethod(const BSTSmartPointer<ObjectTypeInfo>& a_objectType, const BSFixedString& a_fnName, const BSFixedString& a_stateName, BSTSmartPointer<ObjectTypeInfo>& a_outType, BSTSmartPointer<IFunction>& a_outFunc);  // address unknown

		void PrepareSaveTables();  // 0x12658D0

		bool WriteObjectTable(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle);
		bool WriteArrayTable(SaveStorageWrapper* a_wrapper);
		bool WriteStackTable(SaveStorageWrapper* a_wrapper);
		bool WriteObjects(SaveStorageWrapper* a_wrapper);
		bool WriteArrays(SaveStorageWrapper* a_wrapper);
		bool WriteStacks(SaveStorageWrapper* a_wrapper);
		bool WriteFunctionMessages(SaveStorageWrapper* a_wrapper);
		bool WriteSuspendedStacks(SaveStorageWrapper* a_wrapper);
		bool WriteQueuedUnbinds(SaveStorageWrapper* a_wrapper);

		void DiscardRunningStack(const BSTSmartPointer<Stack>& a_stack);
		bool CreateDetachedObject(const BSFixedString& a_className, BSTSmartPointer<Object>& a_objPtr);

		bool ReadObjectTable(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, std::uint32_t* a_objectCount, bool* a_loadOk);
		bool ReadArrayTable(LoadStorageWrapper* a_wrapper, std::uint32_t* a_arrayCount, bool* a_loadOk);
		bool ReadStackTable(LoadStorageWrapper* a_wrapper, std::uint32_t* a_stackCount, bool* a_loadOk);
		bool ReadObjects(LoadStorageWrapper* a_wrapper, std::uint32_t a_objectCount, bool* a_loadOk, std::unordered_set<VMStackID>& a_pendingResetOwners);
		bool ReadArrays(LoadStorageWrapper* a_wrapper, std::uint32_t a_arrayCount, bool* a_loadOk);
		bool ReadStacks(LoadStorageWrapper* a_wrapper, std::uint32_t a_stackCount, bool* a_loadOk);
		bool ReadFunctionMessages(LoadStorageWrapper* a_wrapper, bool* a_loadOk);
		bool ReadSuspendedStacks(LoadStorageWrapper* a_wrapper, BSTCommonStaticMessageQueue<SuspendedStack, 128>* a_queue, BSTArray<SuspendedStack>* a_overflow, bool* a_loadOk);
		bool ReadQueuedUnbinds(LoadStorageWrapper* a_wrapper, bool* a_loadOk);
		void SuspendPendingResetOwners(const std::unordered_set<VMStackID>& a_owners);

		// Members
		BSTSmartPointer<VMInterface> vmInterface;
		TaskletManager               taskletManager;
		SuspendedStackManager        suspendedStackManager;
		// DIVERGENCE: Update window state, see TaskletUpdateWindow.h
		std::atomic<UpdateWindow::Request*> updateRequests{ UpdateWindow::Closed() };  // Head of the pushed requests (LIFO), or Closed()
		CompatibilityHelper                 compatibilityHelper{};
	};
}

#pragma clang diagnostic pop