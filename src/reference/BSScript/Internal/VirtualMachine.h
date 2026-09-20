#pragma once
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field"

#include "RE/V/VirtualMachine.h"
#include "RE/C/CodeTasklet.h"
#include "../../Stub.h"

namespace Source::BSScript::Internal
{
	using namespace RE;
	using namespace RE::BSScript;
	using namespace RE::BSScript::Internal;

	class VirtualMachine :	public IVirtualMachine,            // 0000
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
			std::uint32_t           pad0C;     // 0C
		};
		static_assert(sizeof(QueuedUnbindRefs) == 0x10);

		enum class FreezeState
		{
			kNotFrozen = 0,
			kFreezing,
			kFrozen
		};

		~VirtualMachine() override
		{
			LOG_AND_EXIT("ERROR: VirtualMachine cleaned up unexpectedly!");
		}

		explicit VirtualMachine(ErrorLogger* a_errorLogger, IMemoryPagePolicy* a_memoryPagePolicy, IObjectHandlePolicy* a_handlePolicy, ObjectBindPolicy* a_objectBindPolicy,
			IFreezeQuery* a_freezeQuery, IStackCallbackSaveInterface* a_stackCallbackSaveInterface, IProfilePolicy* a_profilePolicy, ISavePatcherInterface* a_savePatcherInterface) :
		errorLogger(a_errorLogger), memoryPagePolicy(a_memoryPagePolicy), handlePolicy(a_handlePolicy), objectBindPolicy(a_objectBindPolicy), freezeQuery(a_freezeQuery),
		stackCallbackSaveInterface(a_stackCallbackSaveInterface), profilePolicy(a_profilePolicy), savePatcherInterface(a_savePatcherInterface)
		{
			using objectTypeMapType = BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>;

			auto linkerPtr = reinterpret_cast<LinkerProcessor*>(&linker);
			CALL(0x1287700, LinkerProcessor*, LinkerProcessor*, ErrorLogger*, objectTypeMapType*)(linkerPtr, errorLogger, &objectTypeMap);

			// Potential overkill, but clearing all lists/maps/etc. just in case
			objectTypeMap.clear();
			typeIDToObjectType.clear();
			objectTypeToTypeID.clear();
			typesToUnload.clear();
			overflowFuncMsgs.clear();
			vmTasks.clear();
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

			// --- These require real VTables, and CLIB-NG does not implement the VFuncs so we must do hacky workarounds for now ----
			const auto BSTCommonLLMessageQueueVtblAddr = 0x18476C0;
			const auto funcMsgPoolPtr = reinterpret_cast<BSTStaticFreeList<FunctionMessage, 1024>*>(&funcMsgPool);
			const auto funcMsgQueuePtr = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
			funcMsgQueuePtr->freeList = funcMsgPoolPtr;
			funcMsgQueuePtr->tail = &funcMsgQueuePtr->head;
			*(reinterpret_cast<void**>(&funcMsgQueue)) = REL::Relocation<void*>(REL::Offset(BSTCommonLLMessageQueueVtblAddr)).get();

			const auto BSTCommonStaticMessageQueueVtblAddr = 0x1847770;
			*(reinterpret_cast<void**>(&suspendQueue1)) = REL::Relocation<void*>(REL::Offset(BSTCommonStaticMessageQueueVtblAddr)).get();
			*(reinterpret_cast<void**>(&suspendQueue2)) = REL::Relocation<void*>(REL::Offset(BSTCommonStaticMessageQueueVtblAddr)).get();
			// -----------------------------------------------------------------------------



			uiWaitingFunctionMessages = 0;
			overstressed = false;
			initialized = false;
			unk93D8 = 0;
			nextArrayToClean = 0;
			scriptCount = 0;
			arrayCount = 0;

			stacksToResume = reinterpret_cast<BSTCommonStaticMessageQueue<SuspendedStack, 128>*>(&suspendQueue1);
			stacksToResumeOverflow = &overflowSuspendArray1;
			stacksToSuspend = reinterpret_cast<BSTCommonStaticMessageQueue<SuspendedStack, 128>*>(&suspendQueue2);
			stacksToSuspendOverflow = &overflowSuspendArray2;


			objectBindPolicy->vm = this;
			objectBindPolicy->bindInterface = static_cast<IVMObjectBindInterface*>(this); // TODO: May need to verify this works
			initialized = true;
			linkerPtr->vm = this;
		}


		// IVirtualMachine VFuncs
		STUB_VFUNC(0x1276E50, void, VirtualMachine, SetLinkedCallback, ITypeLinkedCallback*)
		STUB_VFUNC(0x1257760, void, VirtualMachine, TraceStack, const char*, VMStackID, Severity)
		STUB_VFUNC(0x1257700, void, VirtualMachine, FormatAndPostMessage, const char*, Severity)
		STUB_VFUNC(0x1256F30, void, VirtualMachine, Update, float)
		STUB_VFUNC(0x12575B0, void, VirtualMachine, UpdateTasklets, float)
		STUB_VFUNC(0x1257670, void, VirtualMachine, SetOverstressed, bool)
		STUB_CONST_VFUNC(0x1257680, bool, VirtualMachine, IsCompletelyFrozen)
		STUB_VFUNC(0x12578D0, bool, VirtualMachine, RegisterObjectType, VMTypeID, const char*)
		STUB_VFUNC(0x1257CA0, bool, VirtualMachine, GetScriptObjectType1, const BSFixedString&, BSTSmartPointer<ObjectTypeInfo>&)
		STUB_VFUNC(0x1257B70, bool, VirtualMachine, GetScriptObjectType2, VMTypeID, BSTSmartPointer<ObjectTypeInfo>&)
		STUB_CONST_VFUNC(0x1257FA0, bool, VirtualMachine, GetScriptObjectTypeNoLoad1, const BSFixedString&, BSTSmartPointer<ObjectTypeInfo>&)
		STUB_CONST_VFUNC(0x1257D70, bool, VirtualMachine, GetScriptObjectTypeNoLoad2, VMTypeID, BSTSmartPointer<ObjectTypeInfo>&)
		STUB_CONST_VFUNC(0x12580E0, bool, VirtualMachine, GetTypeIDForScriptObject, const BSFixedString&, VMTypeID&)
		STUB_CONST_VFUNC(0x12581B0, void, VirtualMachine, GetScriptObjectsWithATypeID, BSScrapArray<BSFixedString>&)
		STUB_VFUNC(0x12582C0, bool, VirtualMachine, GetParentNativeType, const BSFixedString&, BSTSmartPointer<ObjectTypeInfo>&)
		STUB_VFUNC(0x1258550, bool, VirtualMachine, TypeIsValid, const BSFixedString&)
		STUB_VFUNC(0x12585E0, bool, VirtualMachine, ReloadType, const char*)
		STUB_VFUNC(0x1262AE0, void, VirtualMachine, TasksToJobs, BSJobs::JobList&)
		// TODO: This was partially reversed, but the args could be anything
		STUB_CONST_VFUNC(0x12587E0, void, VirtualMachine, CalculateFullReloadList, std::uint64_t, std::uint64_t)
		STUB_VFUNC(0x1258A00, bool, VirtualMachine, CreateObject1, const BSFixedString&, void*, BSTSmartPointer<Object>&)
		STUB_VFUNC(0x12589A0, bool, VirtualMachine, CreateObject2, const BSFixedString&, BSTSmartPointer<Object>&)
		STUB_VFUNC(0x1258BD0, bool, VirtualMachine, CreateArray1, const TypeInfo&, std::uint32_t, BSTSmartPointer<Array>&)
		STUB_VFUNC(0x1258AB0, bool, VirtualMachine, CreateArray2, TypeInfo::RawType, const BSFixedString&, std::uint32_t, BSTSmartPointer<Array>&)
		STUB_VFUNC(0x1258CB0, bool, VirtualMachine, BindNativeMethod, IFunction*)
		STUB_VFUNC(0x1258F60, void, VirtualMachine, SetCallableFromTasklets1, const char*, const char*, const char*, bool)
		STUB_VFUNC(0x1258F30, void, VirtualMachine, SetCallableFromTasklets2, const char*, const char*, bool)
		STUB_VFUNC(0x12592E0, void, VirtualMachine, ForEachBoundObject, VMHandle, IForEachScriptObjectFunctor*)
		STUB_CONST_VFUNC(0x12594D0, bool, VirtualMachine, FindBoundObject, VMHandle, const char*, BSTSmartPointer<Object>&)
		STUB_VFUNC(0x1259580, void, VirtualMachine, MoveBoundObjects, VMHandle, VMHandle)
		STUB_VFUNC(0x12598C0, void, VirtualMachine, ResetAllBoundObjects, VMHandle)
		STUB_VFUNC(0x1259B00, bool, VirtualMachine, CastObject, const BSTSmartPointer<Object>&, const BSTSmartPointer<ObjectTypeInfo>&, BSTSmartPointer<Object>&)
		STUB_VFUNC(0x1259CE0, bool, VirtualMachine, SetPropertyValue, BSTSmartPointer<Object>&, const char*, Variable&)
		STUB_VFUNC(0x125A200, bool, VirtualMachine, GetPropertyValue, BSTSmartPointer<Object>&, const char*, Variable&)
		STUB_CONST_VFUNC(0x125A630, bool, VirtualMachine, GetVariableValue1, const BSTSmartPointer<Object>&, std::uint32_t, Variable&)
		STUB_CONST_VFUNC(0x125A530, bool, VirtualMachine, GetVariableValue2, VMHandle, const BSFixedString&, std::int32_t, Variable&)
		STUB_VFUNC(0x125A700, void, VirtualMachine, SendEvent, VMHandle, const BSFixedString&, IFunctionArguments*)
		STUB_VFUNC(0x125AAB0, void, VirtualMachine, SendEventAll, const BSFixedString&, IFunctionArguments*)
		STUB_VFUNC(0x125ABD0, bool, VirtualMachine, DispatchStaticCall, const BSFixedString&, const BSFixedString&, IFunctionArguments*, BSTSmartPointer<IStackCallbackFunctor>&)
		STUB_VFUNC(0x125B0F0, bool, VirtualMachine, DispatchMethodCall1, BSTSmartPointer<Object>&, const BSFixedString&, IFunctionArguments*, BSTSmartPointer<IStackCallbackFunctor>&)
		STUB_VFUNC(0x125B000, bool, VirtualMachine, DispatchMethodCall2, VMHandle, const BSFixedString&, const BSFixedString&, IFunctionArguments*, BSTSmartPointer<IStackCallbackFunctor>&);

		// TODO: Args need reversing
	    bool DispatchUnboundMethodCall(void) override {
	    	LOG_AND_EXIT("ERROR: DispatchUnboundMethodCall invoked, but args are not known at this time");
			return false;
	    }

		STUB_CONST_VFUNC(0x125B8A0, bool, VirtualMachine, IsWaitingOnLatent, VMStackID)
		STUB_VFUNC(0x125B9D0, void, VirtualMachine, ReturnFromLatent, VMStackID, const Variable&)

		STUB_VFUNC(0x125BE10, ErrorLogger*, VirtualMachine, GetErrorLogger)
		STUB_VFUNC(0x125BE30, IObjectHandlePolicy*, VirtualMachine, GetObjectHandlePolicy1)
		STUB_CONST_VFUNC(0x125BE20, IObjectHandlePolicy*, VirtualMachine, GetObjectHandlePolicy2)

		STUB_VFUNC(0x125BE50, ObjectBindPolicy*, VirtualMachine, GetObjectBindPolicy1)
		STUB_CONST_VFUNC(0x125BE40, ObjectBindPolicy*, VirtualMachine, GetObjectBindPolicy2)
		STUB_VFUNC(0x125BE60, ISavePatcherInterface*, VirtualMachine, GetSavePatcherInterface)
		STUB_VFUNC(0x125BE70, void, VirtualMachine, RegisterForLogEvent, BSTEventSink<LogEvent>*)
		STUB_VFUNC(0x125BEE0, void, VirtualMachine, UnregisterForLogEvent, BSTEventSink<LogEvent>*)
		STUB_VFUNC(0x125BF50, void, VirtualMachine, RegisterForStatsEvent, BSTEventSink<StatsEvent>*)
		STUB_VFUNC(0x125BFB0, void, VirtualMachine, UnregisterForStatsEvent, BSTEventSink<StatsEvent>*)

		// IVMObjectBindInterface VFuncs
		STUB_CONST_VFUNC(0x125C010, VMHandle, IVMObjectBindInterface, GetBoundHandle, const BSTSmartPointer<Object>&)
		STUB_VFUNC(0x125C040, bool, IVMObjectBindInterface, TypeCanBeBound, const BSFixedString&, VMHandle)
		STUB_VFUNC(0x125C1F0, void, IVMObjectBindInterface, BindObject, BSTSmartPointer<Object>&, VMHandle, bool)
		STUB_VFUNC(0x125C3A0, void, IVMObjectBindInterface, HandleLoadedBinding, BSTSmartPointer<Object>&, VMHandle, bool)
		STUB_VFUNC(0x125CC00, void, IVMObjectBindInterface, RemoveAllBoundObjects, VMHandle)
		STUB_VFUNC(0x125CDC0, void, IVMObjectBindInterface, RemoveAllDiskLoadedBoundObjects, VMHandle)
		STUB_VFUNC(0x125D070, void, IVMObjectBindInterface, HandleCObjectDeletion, VMHandle)
		STUB_VFUNC(0x125D270, void, IVMObjectBindInterface, UnbindObject, const BSTSmartPointer<Object>&)
		STUB_VFUNC(0x125DA20, bool, IVMObjectBindInterface, CreateObjectWithProperties, const BSFixedString&, std::uint32_t, BSTSmartPointer<Object>&)
		STUB_VFUNC(0x125DBD0, bool, IVMObjectBindInterface, InitObjectProperties, BSTSmartPointer<Object>&, void*, bool)

		// IVMSaveLoadInterface
		STUB_VFUNC(0x125E550, void, IVMSaveLoadInterface, SaveGame, SaveStorageWrapper*, SkyrimScript::SaveFileHandleReaderWriter*, bool)
		STUB_VFUNC(0x125EA80, void, IVMSaveLoadInterface, LoadGame, LoadStorageWrapper*, SkyrimScript::SaveFileHandleReaderWriter*)
		STUB_VFUNC(0x125F5B0, void, IVMSaveLoadInterface, MarkSaveInvalid, BSStorage*)
		STUB_VFUNC(0x125F630, std::byte, IVMSaveLoadInterface, GetSaveGameVersion)
		STUB_VFUNC(0x125F640, void, IVMSaveLoadInterface, CleanupSave)
		void Unk_06(void) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_06 called but not reversed!")
	    }
		STUB_VFUNC(0x125F7C0, void, IVMSaveLoadInterface, DropAllRunningData)
		void Unk_08([[maybe_unused]] void* unk) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_08 called but not reversed!");
	    }
		void Unk_09(void) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_09 called but not reversed!");
	    }
		void Unk_0A([[maybe_unused]] VMHandle a_handle, [[maybe_unused]] Object** a_out) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_0A called but not reversed!");
	    }
		void Unk_0B([[maybe_unused]] void* unk) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_0B called but not reversed!");
	    }
		void Unk_0C(void) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_0C called but not reversed!");
	    }
		void Unk_0D([[maybe_unused]] VMHandle a_handle, [[maybe_unused]] Array** a_out) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_0D called but not reversed!");
	    }
		void Unk_0E([[maybe_unused]] LoadStorageWrapper* a_storage, [[maybe_unused]] void* unk) override
	    {
	    	LOG_AND_EXIT("ERROR: Unk_0E called but not reversed!");
	    }

		STUB_VFUNC(0x12606C0, bool, IVMSaveLoadInterface, GetStackByID, VMStackID, Stack**)
		STUB_VFUNC(0x1273940, WritableStringTable, IVMSaveLoadInterface, GetWritableStringTable)
		STUB_VFUNC(0x1273930, const WritableStringTable, IVMSaveLoadInterface, GetWritableStringTable2)
		STUB_VFUNC(0x1273910, ReadableStringTable, IVMSaveLoadInterface, GetReadableStringTable)
		using typeTableMap = BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>*;
		using constTypeTableMap = const BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>*;
		STUB_VFUNC(0x1273960, typeTableMap, IVMSaveLoadInterface, GetWritableTypeTable)
		STUB_VFUNC(0x1273950, constTypeTableMap, IVMSaveLoadInterface, GetWritableTypeTable2)
		STUB_VFUNC(0x1273920, typeTableMap, IVMSaveLoadInterface, GetReadableTypeTable)
		STUB_VFUNC(0x12607B0, bool, IVMSaveLoadInterface, CreateEmptyTasklet, Stack*, RE::BSScript::Internal::CodeTasklet**)

		// IVMDebugInterface
		STUB_VFUNC(0x12608A0, void, IVMDebugInterface, DumpRunningStacksToLog)

		// Use Skyrim's MemoryManager for allocation
		TES_HEAP_REDEFINE_NEW()
	private:
		// Members
		ErrorLogger*                                                errorLogger;                 // 0080
		IMemoryPagePolicy*                                          memoryPagePolicy;            // 0088
		IObjectHandlePolicy*                                        handlePolicy;                // 0090
		ObjectBindPolicy*                                           objectBindPolicy;            // 0098
		IFreezeQuery*                                               freezeQuery;                 // 00A0
		IStackCallbackSaveInterface*                                stackCallbackSaveInterface;  // 00A8
		IProfilePolicy*                                             profilePolicy;               // 00B0
		ISavePatcherInterface*                                      savePatcherInterface;        // 00B8
		mutable BSSpinLock                                          typeInfoLock {};                // 00C0
		void*                                             linker[0x12];                      // 00C8 - TODO: Proper type requires proper VFuncs (re-implementation of LinkerProcessor
		BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>  objectTypeMap {};               // 0158
		BSTHashMap<VMTypeID, BSFixedString>                         typeIDToObjectType {};          // 0188
		BSTHashMap<BSFixedString, VMTypeID>                         objectTypeToTypeID {};          // 01B8
		BSTArray<BSTSmartPointer<ObjectTypeInfo>>                   typesToUnload;               // 01E8
		mutable BSSpinLock                                          funcQueueLock;               // 0200
		void*                    funcMsgPool[0x1003];                 // 0208 - TODO: Proper type requires proper VFuncs
		void*                    funcMsgQueue[0x5] {};                // 8220 - TODO: Proper type requires proper VFuncs
		BSTArray<FunctionMessage>                                   overflowFuncMsgs;            // 8248
		BSTArray<CodeTasklet*>                                      vmTasks;                     // 8260
		std::uint32_t                                               uiWaitingFunctionMessages;   // 8278
		bool                                                        overstressed;                // 827C
		bool                                                        initialized;                 // 827D
		std::uint16_t                                               pad827E{};                     // 827E
		void*            suspendQueue1[0x104] {};               // 8280 - TODO: Proper type requires proper VFuncs
		void*            suspendQueue2[0x104] {};               // 8AA0 - TODO: Proper type requires proper VFuncs
		BSTArray<SuspendedStack>                                    overflowSuspendArray1;       // 92C0
		BSTArray<SuspendedStack>                                    overflowSuspendArray2;       // 92D8
		mutable BSSpinLock                                          suspendQueueLock;            // 92F0
		BSTCommonStaticMessageQueue<SuspendedStack, 128>*           stacksToResume;              // 92F8 - ref to suspendQueue2
		BSTArray<SuspendedStack>*                                   stacksToResumeOverflow;      // 9300 - ref to overflowSuspendArray2
		BSTCommonStaticMessageQueue<SuspendedStack, 128>*           stacksToSuspend;             // 9308 - ref to suspendQueue1
		BSTArray<SuspendedStack>*                                   stacksToSuspendOverflow;     // 9310 - ref to overflowSuspendArray1
		mutable BSSpinLock                                          runningStacksLock;           // 9318
		BSTHashMap<VMStackID, BSTSmartPointer<Stack>>               allRunningStacks;            // 9320
		BSTHashMap<VMStackID, BSTSmartPointer<Stack>>               waitingLatentReturns {};        // 9350
		VMStackID                                                   nextStackID { 0 };                 // 9380
		mutable BSSpinLock                                          frozenStacksLock;            // 9384
		std::uint32_t                                               pad938C {};                     // 938C
		Stack*														frozenStacks { nullptr };                // 9390
		std::uint32_t                                               frozenStacksCount { 0 };           // 9398
		REX::EnumSet<FreezeState, std::uint32_t>                    freezeState;                 // 939C
		mutable BSSpinLock                                          attachedScriptsLock;         // 93A0
		BSTHashMap<VMHandle, BSTSmallSharedArray<AttachedScript>>   attachedScripts {};             // 93A8
		std::uint32_t                                               unk93D8;                     // 93D8
		std::uint32_t                                               unk93DC {};                     // 93DC - Might be padding?
		BSTArray<BSTSmartPointer<Object>>                           objectsAwaitingCleanup;      // 93E0
		mutable BSSpinLock                                          arraysLock;                  // 93F8
		std::uint32_t                                               nextArrayToClean;            // 9400
		std::uint32_t                                               pad9404 {};                     // 9404
		BSTArray<BSTSmartPointer<Array>>                            arrays;                      // 9408
		mutable BSSpinLock                                          objectResetLock;             // 9420
		BSTArray<BSTSmartPointer<Object>>                           objectsAwaitingReset;        // 9428
		mutable BSSpinLock                                          objectLock;                  // 9440 - Used for objectTable/arrayTable
		BSTHashMap<VMHandle, BSTSmartPointer<Object>>               objectTable;                 // 9448 - Used when loading a save
		BSTHashMap<VMHandle, BSTSmartPointer<Array>>                arrayTable;                  // 9478 - Used when loading a save
		mutable BSSpinLock                                          queuedUnbindLock;            // 94A8
		BSTArray<QueuedUnbindRefs>                                  queuedUnbinds;               // 94B0
		std::byte                                                   saveGameVersion { 0 };             // 94C8 - Set when loading a save
		std::uint32_t                                               scriptCount;                 // 94CC - number of attached scripts
		std::uint32_t                                               arrayCount;                  // 94D0 - number of arrays
		WritableStringTable                                         writableStringTable {};         // 94D8 - Created/Used only while saving
		ReadableStringTable                                         readableStringTable {};         // 94F0 - Created/Used only while loading a save
		BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* writeableTypeTable {};          // 9508 - Created/Used only while saving
		BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* readableTypeTable {};           // 9510 - Created/Used only while loading a save
	};
	static_assert(!std::is_abstract_v<VirtualMachine>, "VirtualMachine must be a concrete (non-abstract) class, fully implemented or stubbed");
	static_assert(sizeof(VirtualMachine) == 0x9518);
}

inline RE::BSScript::IVMDebugInterface::~IVMDebugInterface() = default;
inline RE::BSScript::IVMSaveLoadInterface::~IVMSaveLoadInterface() = default;
inline RE::BSScript::IVMObjectBindInterface::~IVMObjectBindInterface() = default;
inline RE::BSScript::IVirtualMachine::~IVirtualMachine() = default;
#pragma clang diagnostic pop