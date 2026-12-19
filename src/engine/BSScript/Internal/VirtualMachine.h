#pragma once
// DIVERGENCE: Publish the active VM to the profiling interface.
#include "profile/Profiler.h"
#include "profile/Lifecycle.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field"

#include "../../Stub.h"
#include "../../Tasklet/TaskletUpdateWindow.h"
#include "CodeTasklet.h"
#include "RE/C/CodeTasklet.h"
#include "RE/V/VirtualMachine.h"
#include "engine/BSScript/IVirtualMachine.h"
#include "engine/BSScript/LinkerProcessor.h"
#include "engine/Compatibility/CompatibilityHelper.h"
#include "engine/Stack/Suspension/SuspendedStackManager.h"
#include "engine/Tasklet/TaskletManager.h"

namespace Engine::BSScript::Internal
{
	using namespace RE;
	using namespace RE::BSScript;
	using namespace RE::BSScript::Internal;

	class VirtualMachine : public IVirtualMachine,            // 0000
						   public IVMObjectBindInterface,     // 0010
						   public IVMSaveLoadInterface,       // 0018
						   public IVMDebugInterface,          // 0020
						   public BSTEventSource<StatsEvent>  // 0028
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

		~VirtualMachine() override
		{
			// DIVERGENCE: Stop identifying this VM before teardown.
			OpenPapyrus::Lifecycle::SetResolver(nullptr);
			OpenPapyrus::Profile::SetVM(nullptr);
			VirtualMachine::DropAllRunningData();
			// TODO: Rest of manual cleanup logic
			// Should only trigger when quitting the game, no need for any special cleanup logic
		}

		explicit VirtualMachine(ErrorLogger* a_errorLogger, IMemoryPagePolicy* a_memoryPagePolicy, IObjectHandlePolicy* a_handlePolicy, ObjectBindPolicy* a_objectBindPolicy,
			IFreezeQuery* a_freezeQuery, IStackCallbackSaveInterface* a_stackCallbackSaveInterface, IProfilePolicy* a_profilePolicy, ISavePatcherInterface* a_savePatcherInterface);

		// IVirtualMachine VFuncs
		void SetLinkedCallback(ILoader* a_callback) override;

		void TraceStack(const char* a_str, VMStackID a_stackID, Severity a_severity) override;

		void FormatAndPostMessage(const char* a_message, Severity a_severity) override;

		void Update(float a_budget) override;

		void UpdateTasklets(float a_budget) override;

		void SetOverstressed(bool a_set) override;

		bool IsCompletelyFrozen() const override;

		bool RegisterObjectType(VMTypeID a_typeID, const char* a_className) override;

		bool GetScriptObjectType1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) override;

		bool GetScriptObjectType2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) override;

		bool GetScriptObjectTypeNoLoad1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const override;

		bool GetScriptObjectTypeNoLoad2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const override;

		bool GetTypeIDForScriptObject(const BSFixedString& a_className, VMTypeID& a_outTypeID) const override;

		void GetScriptObjectsWithATypeID(BSScrapArray<BSFixedString>& a_classes) const override;

		bool GetParentNativeType(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) override;

		bool TypeIsValid(const BSFixedString& a_className) override;

		bool ReloadType(const char* a_className) override;

		void TasksToJobs(BSJobs::JobList& a_jobList) override;

		void CalculateFullReloadList(BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_reloadList) const override;

		bool CreateObject1(const BSFixedString& a_className, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, BSTSmartPointer<Object>& a_result) override;

		bool CreateObject2(const BSFixedString& a_className, BSTSmartPointer<Object>& a_result) override;

		bool CreateArray1(const TypeInfo& a_arrayTypeInfo, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr) override;

		bool CreateArray2(TypeInfo::RawType a_elementTypeID, const BSFixedString& a_className, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr) override;

		bool BindNativeMethod(IFunction* a_nativeFunc) override;

		void SetCallableFromTasklets1(const char* a_className, const char* a_stateName, const char* a_fnName, bool a_callable) override;

		void SetCallableFromTasklets2(const char* a_className, const char* a_fnName, bool a_callable) override;
#if defined(EXCLUSIVE_SKYRIM_VR)
		// NOTE: This is somewhat fragile. std::function matches VR currently, but this is an implementation detail of MSVC, so any other toolsets could be different!
		void ForEachBoundObjectVR(VMHandle a_handle, std::function<RE::BSContainer::ForEachResult(RE::BSScript::Object*, bool)> a_functor) override;
#endif
		void ForEachBoundObject(VMHandle a_handle, IForEachScriptObjectFunctor* a_functor) override;
#if defined(EXCLUSIVE_SKYRIM_VR)
		bool ObjectHasMemberMethod(Object* a_object, const BSFixedString& a_fnName) override;
#endif
		bool FindBoundObject(VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result) const override;

		void MoveBoundObjects(VMHandle a_from, VMHandle a_to) override;

		void ResetAllBoundObjects(VMHandle a_handle) override;

		bool CastObject(const BSTSmartPointer<Object>& a_fromObjPtr, const BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_toTypeInfoPtr, BSTSmartPointer<Object>& a_toObjPtr) override;

		bool SetPropertyValue([[maybe_unused]] BSTSmartPointer<Object>& a_obj, [[maybe_unused]] const char* a_propertyName, [[maybe_unused]] Variable& a_setVal) override;

		bool GetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, BSTSmartPointer<IStackCallbackFunctor>& a_callback) override;

		bool GetVariableValue1(const BSTSmartPointer<Object>& a_obj, std::uint32_t a_index, Variable& a_out) const override;

		bool GetVariableValue2(VMHandle a_handle, const BSFixedString& a_className, std::int32_t a_variableIndex, Variable& a_out) const override;

		void SendEvent(VMHandle a_handle, const BSFixedString& a_eventName, IFunctionArguments* a_args) override;

		void SendEventAll(const BSFixedString& a_eventName, IFunctionArguments* a_args) override;

		bool DispatchStaticCall(const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result) override;

		bool DispatchMethodCall1(BSTSmartPointer<Object>& a_obj, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result) override;

		bool DispatchMethodCall2(VMHandle a_handle, const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result) override;

		// TODO: Args need reversing
		bool DispatchUnboundMethodCall(VMHandle a_handle, void* unk, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result) override;

		bool IsWaitingOnLatent(VMStackID a_stackID) const override;

		void ReturnFromLatent(VMStackID a_stackID, const Variable& a_val) override;

		ErrorLogger* GetErrorLogger() override;

		IObjectHandlePolicy* GetObjectHandlePolicy1() override;

		IObjectHandlePolicy* GetObjectHandlePolicy2() const override;

		ObjectBindPolicy* GetObjectBindPolicy1() override;

		ObjectBindPolicy* GetObjectBindPolicy2() const override;

		ISavePatcherInterface* GetSavePatcherInterface() override;

		void RegisterForLogEvent(BSTEventSink<LogEvent>* logEventSink) override;

		void UnregisterForLogEvent(BSTEventSink<LogEvent>* logEventSink) override;

		void RegisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink) override;

		void UnregisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink) override;

		// IVMObjectBindInterface VFuncs
		VMHandle GetBoundHandle(const BSTSmartPointer<Object>& a_objPtr) const override;

		bool TypeCanBeBound(const BSFixedString& a_className, VMHandle a_handle) override;

		void BindObject(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded) override;

		void HandleLoadedBinding(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded) override;

		void RemoveAllBoundObjects(VMHandle a_handle) override;

		void RemoveAllDiskLoadedBoundObjects(VMHandle a_handle) override;

		void HandleCObjectDeletion(VMHandle a_handle) override;

		void UnbindObject([[maybe_unused]] const BSTSmartPointer<Object>& a_objPtr) override;

		bool CreateObjectWithProperties(const BSFixedString& a_className, std::uint32_t a_numProperties, BSTSmartPointer<Object>& a_objPtr) override;

		bool InitObjectProperties(BSTSmartPointer<Object>& a_objPtr, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, std::uint32_t a_numExtraDecrements) override;

		// IVMSaveLoadInterface
		bool SaveGame(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool a_bForceResetState) override;

		bool LoadGame(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool* a_loadOk, bool* a_saveInvalid) override;

		void MarkSaveInvalid(BSStorage* a_storage) override;

		std::uint16_t GetSaveGameVersion() override;

		void CleanupSave() override;

		void CleanupObjects() override;

		void DropAllRunningData() override;

		// TODO: not a VMHandle: this is the Object's address, an opaque key that links references inside one save file
		std::uint64_t GetObjectSaveID(Object* a_obj) override;

		void Unk_09(void) override;

		bool GetSavedObject(VMHandle a_handle, BSTSmartPointer<Object>& a_out) override;

		std::uint64_t GetArraySaveID(Array* a_array) override;

		void Unk_0C(void) override;

		bool GetSavedArray(VMHandle a_handle, BSTSmartPointer<Array>& a_out) override;

		bool ReadVMHandle(LoadStorageWrapper* a_wrapper, VMHandle& a_outHandle) override;

		bool GetStackByID(VMStackID a_stackID, BSTSmartPointer<Stack>& a_out) override;

		WritableStringTable* GetWritableStringTable() override;

		const WritableStringTable* GetWritableStringTable2() override;

		ReadableStringTable* GetReadableStringTable() override;

		WritableTypeTable* GetWritableTypeTable() override;

		const WritableTypeTable* GetWritableTypeTable2() override;

		ReadableTypeTable* GetReadableTypeTable() override;

		bool CreateEmptyTasklet(Stack* a_stack, BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_outTasklet) override;

		// IVMDebugInterface
		void DumpRunningStacksToLog() override;

		TES_HEAP_REDEFINE_NEW()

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
		struct NativeCallResult
		{
			IFunction::CallResult status{};
			bool held{};
		};
		bool          RunNativeOnUpdateThread(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFunction>& a_function, NativeCallResult& a_resultOut);  // Tasklet worker side
		void          ProcessUpdateWindow(float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart);
		std::uint32_t ServeUpdateRequests(UpdateWindow::Request* a_list);
		void          OpenUpdateWindow();
		void          CloseUpdateWindow();
		// ---------------------------------------------------------------------------------------------------- //

		// DIVERGENCE: Stack creation is publicly accessible for Papyrus API
		void CreateStack(Stack::StackType a_type, BSTSmartPointer<IStackCallbackFunctor>& a_callbackFunctor, BSTSmartPointer<Stack>& a_outStack);  // 0x12641F0
		void CleanupStack(const BSTSmartPointer<Stack>& a_stack);  // 0x12646F0

	private:
		// Compile-time layout guards, defined below the class (a member function so offsetof can name the private members).
		// Never called; it only holds static_asserts.
		static void CheckVanillaLayout() noexcept;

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

		// Members
		ErrorLogger*                                               errorLogger;                                        // 0080
		IMemoryPagePolicy*                                         memoryPagePolicy;                                   // 0088
		IObjectHandlePolicy*                                       handlePolicy;                                       // 0090
		ObjectBindPolicy*                                          objectBindPolicy;                                   // 0098
		IFreezeQuery*                                              freezeQuery;                                        // 00A0
		IStackCallbackSaveInterface*                               stackCallbackSaveInterface;                         // 00A8
		IProfilePolicy*                                            profilePolicy;                                      // 00B0
		ISavePatcherInterface*                                     savePatcherInterface;                               // 00B8
		mutable BSSpinLock                                         typeInfoLock{};                                     // 00C0
		LinkerProcessor                                            linker;                                             // 00C8 -
		BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>> objectTypeMap{};                                    // 0158
		BSTHashMap<VMTypeID, BSFixedString>                        typeIDToObjectType{};                               // 0188
		BSTHashMap<BSFixedString, VMTypeID>                        objectTypeToTypeID{};                               // 01B8
		BSTArray<BSTSmartPointer<ObjectTypeInfo>>                  typesToUnload;                                      // 01E8
		mutable BSSpinLock                                         funcQueueLock;                                      // 0200
		BSTStaticFreeList<FunctionMessage, 1024>                   funcMsgPool;                                        // 0208
		BSTCommonLLMessageQueue<FunctionMessage>                   funcMsgQueue;                                       // 8220
		BSTArray<FunctionMessage>                                  overflowFuncMsgs;                                   // 8248
		BSTArray<CodeTasklet*>                                     vmTasks;                                            // 8260
		std::uint32_t                                              uiWaitingFunctionMessages{ 0 };                     // 8278
		bool                                                       overstressed{ false };                              // 827C
		bool                                                       initialized{ false };                               // 827D
		std::uint16_t                                              pad827E{};                                          // 827E
		BSTCommonStaticMessageQueue<SuspendedStack, 128>           suspendQueue1;                                      // 8280
		BSTCommonStaticMessageQueue<SuspendedStack, 128>           suspendQueue2;                                      // 8AA0
		BSTArray<SuspendedStack>                                   overflowSuspendArray1;                              // 92C0
		BSTArray<SuspendedStack>                                   overflowSuspendArray2;                              // 92D8
		mutable BSSpinLock                                         suspendQueueLock;                                   // 92F0
		BSTCommonStaticMessageQueue<SuspendedStack, 128>*          stacksToResume;                                     // 92F8 - ref to suspendQueue1 (NOT 2 in SkyrimSE)
		BSTArray<SuspendedStack>*                                  stacksToResumeOverflow{ &overflowSuspendArray1 };   // 9300 - ref to overflowSuspendArray1 (NOT 2 in SkyrimSE)
		BSTCommonStaticMessageQueue<SuspendedStack, 128>*          stacksToSuspend;                                    // 9308 - ref to suspendQueue2 (NOT 1 in SkyrimSE)
		BSTArray<SuspendedStack>*                                  stacksToSuspendOverflow{ &overflowSuspendArray2 };  // 9310 - ref to overflowSuspendArray2 (NOT 1 in SkyrimSE)
		mutable BSSpinLock                                         runningStacksLock;                                  // 9318
		BSTHashMap<VMStackID, BSTSmartPointer<Stack>>              allRunningStacks;                                   // 9320
		BSTHashMap<VMStackID, BSTSmartPointer<Stack>>              waitingLatentReturns{};                             // 9350
		VMStackID                                                  nextStackID{ 0 };                                   // 9380
		mutable BSSpinLock                                         frozenStacksLock;                                   // 9384
		std::uint32_t                                              pad938C{};                                          // 938C
		BSTSmartPointer<Stack>                                     frozenStacks{ nullptr };                            // 9390
		std::uint32_t                                              frozenStacksCount{ 0 };                             // 9398
		REX::EnumSet<FreezeState, std::uint32_t>                   freezeState;                                        // 939C
		mutable BSSpinLock                                         attachedScriptsLock;                                // 93A0
		BSTHashMap<VMHandle, BSTSmallSharedArray<AttachedScript>>  attachedScripts{};                                  // 93A8
		std::uint32_t                                              nextObjectToClean;                                  // 93D8
		std::uint32_t                                              unk93DC{};                                          // 93DC - Might be padding?
		BSTArray<BSTSmartPointer<Object>>                          objectsAwaitingCleanup;                             // 93E0
		mutable BSSpinLock                                         arraysLock;                                         // 93F8
		std::uint32_t                                              nextArrayToClean{ 0 };                              // 9400
		std::uint32_t                                              pad9404{};                                          // 9404
		BSTArray<BSTSmartPointer<Array>>                           arrays;                                             // 9408
		mutable BSSpinLock                                         objectResetLock;                                    // 9420
		BSTArray<BSTSmartPointer<Object>>                          objectsAwaitingReset;                               // 9428
		mutable BSSpinLock                                         objectLock;                                         // 9440 - Used for objectTable/arrayTable
		BSTHashMap<VMHandle, BSTSmartPointer<Object>>              objectTable;                                        // 9448 - Used when loading a save
		BSTHashMap<VMHandle, BSTSmartPointer<Array>>               arrayTable;                                         // 9478 - Used when loading a save
		mutable BSSpinLock                                         queuedUnbindLock;                                   // 94A8
		BSTArray<QueuedUnbindRefs>                                 queuedUnbinds;                                      // 94B0
		std::uint16_t                                              saveGameVersion{ 0 };                               // 94C8 - Set when loading a save
		std::uint32_t                                              scriptCount{ 0 };                                   // 94CC - number of attached scripts
		std::uint32_t                                              arrayCount{ 0 };                                    // 94D0 - number of arrays
		WritableStringTable                                        writableStringTable{};                              // 94D8 - Created/Used only while saving
		ReadableStringTable                                        readableStringTable{};                              // 94F0 - Created/Used only while loading a save
		WritableTypeTable                                          writeableTypeTable{};                               // 9508 - Created/Used only while saving
		ReadableTypeTable                                          readableTypeTable{};                                // 9510 - Created/Used only while loading a save
		// ---------------------------------------------- New data here ------------------------------------------------ //
		TaskletManager        taskletManager;
		SuspendedStackManager suspendedStackManager;
		// DIVERGENCE: Update window state, see TaskletUpdateWindow.h
		std::atomic<UpdateWindow::Request*> updateRequests{ UpdateWindow::Closed() };  // Head of the pushed requests (LIFO), or Closed()
		CompatibilityHelper compatibilityHelper{};
	};

	static_assert(!std::is_abstract_v<VirtualMachine>, "VirtualMachine must be a concrete (non-abstract) class, fully implemented or stubbed");
	// The game and other SKSE plugins read this VM through the vanilla layout, so every vanilla member must stay at its vanilla
	// offset and new members may only go after readableTypeTable ("New data here"). sizeof is not asserted on purpose (new data
	// grows it); the end-of-vanilla checks below take its place. Offsets are the member comments above, which match
	// CommonLibSSE-NG RE/V/VirtualMachine.h (its own sizeof(VirtualMachine) == 0x9518 assert). Members are the same on SE/AE/VR
	// (only the vtables differ). -Wno-invalid-offsetof is already set by the project flags (VirtualMachine is not standard-layout).
	inline void VirtualMachine::CheckVanillaLayout() noexcept
	{
		static_assert(offsetof(VirtualMachine, errorLogger) == 0x80);
		static_assert(offsetof(VirtualMachine, memoryPagePolicy) == 0x88);
		static_assert(offsetof(VirtualMachine, handlePolicy) == 0x90);
		static_assert(offsetof(VirtualMachine, objectBindPolicy) == 0x98);
		static_assert(offsetof(VirtualMachine, freezeQuery) == 0xA0);
		static_assert(offsetof(VirtualMachine, stackCallbackSaveInterface) == 0xA8);
		static_assert(offsetof(VirtualMachine, profilePolicy) == 0xB0);
		static_assert(offsetof(VirtualMachine, savePatcherInterface) == 0xB8);
		static_assert(offsetof(VirtualMachine, typeInfoLock) == 0xC0);
		static_assert(offsetof(VirtualMachine, linker) == 0xC8);
		static_assert(offsetof(VirtualMachine, objectTypeMap) == 0x158);
		static_assert(offsetof(VirtualMachine, typeIDToObjectType) == 0x188);
		static_assert(offsetof(VirtualMachine, objectTypeToTypeID) == 0x1B8);
		static_assert(offsetof(VirtualMachine, typesToUnload) == 0x1E8);
		static_assert(offsetof(VirtualMachine, funcQueueLock) == 0x200);
		static_assert(offsetof(VirtualMachine, funcMsgPool) == 0x208);
		static_assert(offsetof(VirtualMachine, funcMsgQueue) == 0x8220);
		static_assert(offsetof(VirtualMachine, overflowFuncMsgs) == 0x8248);
		static_assert(offsetof(VirtualMachine, vmTasks) == 0x8260);
		static_assert(offsetof(VirtualMachine, uiWaitingFunctionMessages) == 0x8278);
		static_assert(offsetof(VirtualMachine, overstressed) == 0x827C);
		static_assert(offsetof(VirtualMachine, initialized) == 0x827D);
		static_assert(offsetof(VirtualMachine, suspendQueue1) == 0x8280);
		static_assert(offsetof(VirtualMachine, suspendQueue2) == 0x8AA0);
		static_assert(offsetof(VirtualMachine, overflowSuspendArray1) == 0x92C0);
		static_assert(offsetof(VirtualMachine, overflowSuspendArray2) == 0x92D8);
		static_assert(offsetof(VirtualMachine, suspendQueueLock) == 0x92F0);
		static_assert(offsetof(VirtualMachine, stacksToResume) == 0x92F8);
		static_assert(offsetof(VirtualMachine, stacksToResumeOverflow) == 0x9300);
		static_assert(offsetof(VirtualMachine, stacksToSuspend) == 0x9308);
		static_assert(offsetof(VirtualMachine, stacksToSuspendOverflow) == 0x9310);
		static_assert(offsetof(VirtualMachine, runningStacksLock) == 0x9318);
		static_assert(offsetof(VirtualMachine, allRunningStacks) == 0x9320);
		static_assert(offsetof(VirtualMachine, waitingLatentReturns) == 0x9350);
		static_assert(offsetof(VirtualMachine, nextStackID) == 0x9380);
		static_assert(offsetof(VirtualMachine, frozenStacksLock) == 0x9384);
		static_assert(offsetof(VirtualMachine, frozenStacks) == 0x9390);
		static_assert(offsetof(VirtualMachine, frozenStacksCount) == 0x9398);
		static_assert(offsetof(VirtualMachine, freezeState) == 0x939C);
		static_assert(offsetof(VirtualMachine, attachedScriptsLock) == 0x93A0);
		static_assert(offsetof(VirtualMachine, attachedScripts) == 0x93A8);
		static_assert(offsetof(VirtualMachine, nextObjectToClean) == 0x93D8);
		static_assert(offsetof(VirtualMachine, objectsAwaitingCleanup) == 0x93E0);
		static_assert(offsetof(VirtualMachine, arraysLock) == 0x93F8);
		static_assert(offsetof(VirtualMachine, nextArrayToClean) == 0x9400);
		static_assert(offsetof(VirtualMachine, arrays) == 0x9408);
		static_assert(offsetof(VirtualMachine, objectResetLock) == 0x9420);
		static_assert(offsetof(VirtualMachine, objectsAwaitingReset) == 0x9428);
		static_assert(offsetof(VirtualMachine, objectLock) == 0x9440);
		static_assert(offsetof(VirtualMachine, objectTable) == 0x9448);
		static_assert(offsetof(VirtualMachine, arrayTable) == 0x9478);
		static_assert(offsetof(VirtualMachine, queuedUnbindLock) == 0x94A8);
		static_assert(offsetof(VirtualMachine, queuedUnbinds) == 0x94B0);
		static_assert(offsetof(VirtualMachine, saveGameVersion) == 0x94C8);
		static_assert(offsetof(VirtualMachine, scriptCount) == 0x94CC);
		static_assert(offsetof(VirtualMachine, arrayCount) == 0x94D0);
		static_assert(offsetof(VirtualMachine, writableStringTable) == 0x94D8);
		static_assert(offsetof(VirtualMachine, readableStringTable) == 0x94F0);
		static_assert(offsetof(VirtualMachine, writeableTypeTable) == 0x9508);
		static_assert(offsetof(VirtualMachine, readableTypeTable) == 0x9510);
		// End of the vanilla part, and the first new member starts right there (nothing inserted before it)
		static_assert(offsetof(VirtualMachine, readableTypeTable) + sizeof(ReadableTypeTable) == 0x9518);
		static_assert(offsetof(VirtualMachine, taskletManager) == 0x9518);
	}
}

inline RE::BSScript::IVMDebugInterface::~IVMDebugInterface() = default;

inline RE::BSScript::IVMSaveLoadInterface::~IVMSaveLoadInterface() = default;

inline RE::BSScript::IVMObjectBindInterface::~IVMObjectBindInterface() = default;

inline RE::BSScript::IVirtualMachine::~IVirtualMachine() = default;
#pragma clang diagnostic pop