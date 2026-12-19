#ifndef OPENPAPYRUS_API_H
#define OPENPAPYRUS_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OP_ABI_V1 1u
#define OP_CAP_PROFILE 1u
#define OP_CAP_FILTERS 2u
#define OP_CAP_STACK_WAITS 4u

enum OP_EventKind {
	OP_ATTEMPT = 1, OP_ENTER = 2, OP_RETURN = 4, OP_SUSPEND = 8, OP_RESUME = 16,
	OP_ALL = 31
};
enum OP_Reason {
	OP_NORMAL, OP_LATENT, OP_SCHEDULER, OP_RETRY, OP_ABORT, OP_RESET
};
enum OP_Flags {
	OP_NATIVE = 1, OP_TRUNCATED = 2
};

#pragma pack(push, 8)
typedef struct OP_Event {
	uint64_t sequence;
	uint64_t timestamp_ns;
	uint64_t call_id;
	uint64_t parent_id;
	uint64_t generation;
	uint32_t stack_id;
	uint32_t depth;
	uint32_t thread_id;
	uint32_t kind;
	uint32_t reason;
	uint32_t flags;
	char script[128];
	char state[128];
	char function[128];
} OP_Event;

typedef struct OP_Filter {
	uint32_t kinds;
	uint32_t capacity;
	const char* script;
	const char* function;
} OP_Filter;

typedef struct OP_API {
	uint32_t abi;
	uint32_t size;
	uint64_t capabilities;
	uint64_t (*subscribe)(const OP_Filter*);
	uint32_t (*read)(uint64_t token, OP_Event* out, uint32_t capacity, uint64_t* lost);
	uint32_t (*unsubscribe)(uint64_t token);
	uint32_t (*owns_vm)(const void* vm);
} OP_API;
#pragma pack(pop)

/* ABI 2 extends the table, not the event layout of ABI 1. */
#define OP_ABI_V2 2u
#define OP_CAP_PROCESS 8u
#define OP_CAP_TERMINAL 16u
#define OP_CAP_NATIVE_OBSERVER 32u
#define OP_CAP_VM_LIFECYCLE 64u
#define OP_CAP_STACK_TICKET 128u

enum OP_Operation {
	OP_PROCESS = 1, OP_TERMINAL = 2, OP_NATIVE_CALL = 4,
	OP_SAVE = 8, OP_LOAD = 16, OP_DROP = 32, OP_OPERATIONS = 63
};
enum OP_Status {
	OP_OK = 1, OP_FAILED = 2, OP_EXCEPTION = 3, OP_REMOVED = 4,
	OP_DISCARDED = 5, OP_INVALIDATED = 6
};
enum OP_ResultFlags {
	OP_STACK_FINISHED = 1, OP_STACK_EMPTY = 2,
	OP_LOAD_OK = 4, OP_SAVE_INVALID = 8, OP_LOAD_FLAGS_VALID = 16
};
enum OP_Retire {
	OP_UNKNOWN = 0, OP_DRAINED = 1, OP_BUSY = 2
};

#pragma pack(push, 8)
typedef struct OP_Ticket {
	uint64_t generation;
	uint64_t lifetime;
	uint32_t stack_id;
	uint32_t reserved;
} OP_Ticket;

typedef struct OP_Boundary {
	OP_Ticket ticket;
	uint64_t work_id;
	uint64_t stack_identity; /* Numeric identity only. Never dereference. */
	const void* vm;
	uint32_t operation;
	uint32_t depth;
	uint32_t thread_id;
	uint32_t flags;
} OP_Boundary;

typedef struct OP_Begin {
	OP_Boundary boundary;
	const void* self; /* Borrowed BSScript::Object during begin only. */
	const void* frame;
	const char* script;
	const char* function;
} OP_Begin;

typedef struct OP_End {
	OP_Boundary boundary;
	uint64_t current_generation;
	uint32_t status;
	int32_t result; /* Native CallResult or save/load bool, otherwise -1. */
} OP_End;

typedef struct OP_Listener {
	uint32_t size;
	uint32_t operations;
	void* context;
	uint64_t (*begin)(void* context, const OP_Begin* event);
	void (*end)(void* context, const OP_End* event, uint64_t cookie);
} OP_Listener;

typedef struct OP_API_V2 {
	OP_API base;
	uint64_t (*listen)(const OP_Listener* listener);
	uint32_t (*retire)(uint64_t token);
	uint64_t (*generation)(void);
	uint32_t (*stack_ticket)(const void* vm, const void* stack, uint32_t id, OP_Ticket* out);
} OP_API_V2;
#pragma pack(pop)

/* ABI 3. All pointers in a site are borrowed until the callback returns. */
#define OP_ABI_V3 3u
#define OP_CAP_RESOLVE 256u
#define OP_CAP_RECEIVER 512u
#define OP_CAP_NATIVE_GATE 1024u
#define OP_CAP_COMPLETION 2048u
#define OP_CAP_OBJECT_VISIT 4096u
#define OP_CAP_VM_SNAPSHOT 8192u
#define OP_CAP_VM_SCOPES 16384u
#define OP_CAP_SAVE_CHECK 32768u
#define OP_CAP_TARGET_KIND 65536u
#define OP_CAP_OBJECT_GROUP 131072u
#define OP_CAP_WITH_STACK 262144u
#define OP_CAP_RECEIVER_ORIGIN 524288u
#define OP_CAP_BINDINGS 1048576u
#define OP_CAP_CHECKED_RESUME 2097152u
#define OP_CAP_SCRIPT_VIEW 4194304u
#define OP_CAP_METADATA 8388608u
#define OP_CAP_ARRAYS 16777216u
#define OP_CAP_RESOURCES 33554432u
#define OP_CAP_STACK_VIEWS 67108864u
#define OP_CAP_LATENT_RETURN 134217728u
/* Optional manager entry guard. Re-query ABI 3 after SKSE plugin load. */
#define OP_CAP_SAVE_ADMISSION 536870912u
#define OP_CAP_VM_CHECKPOINTS 268435456u

/* ABI 3 only. Subscribe via v2.listen on the ABI 3 table. Both callbacks
 * are mandatory. This point is outside OP_SCOPES and OP_OPERATIONS.
 * On begin only, cast the argument to const OP_ProfileEntryBegin*.
 * frame is the borrowed top StackFrame. previousFrame and owningFunction
 * are stable for a read-only walk during begin. Do not call the VM.
 * End closes the notification before Call, not the function invocation. */
#define OP_CAP_PROFILE_ENTRY 1073741824u
#define OP_CAP_CHECKED_REPLAY 2147483648u
#define OP_PROFILE_ENTRY 8192u
/* Paired same-thread execution intervals. Borrow frame and ancestry only in begin.
 * flags contains OP_CPU_NATIVE only for native execution. No lifetime ticket.
 * Check size through capabilities2 before reading the new capability word. */
#define OP_CPU_SLICE 16384u
#define OP_CPU_NATIVE 1u
#define OP_CAP2_CPU_SLICE 1ull
typedef struct OP_ProfileEntryBegin {
	OP_Begin begin;
	uint64_t timestamp_ns; /* steady_clock, same domain as OP_Event */
} OP_ProfileEntryBegin;

enum OP_Scope {
	OP_BIND = 64, OP_SEND = 128, OP_SEND_ALL = 256, OP_UPDATE = 512,
	OP_GET_PROPERTY = 1024, OP_SET_PROPERTY = 2048, OP_UNBIND = 4096, OP_SCOPES = 8128
};
enum OP_Point {
	OP_CODE = 1, OP_RAW = 2, OP_RECEIVER = 4, OP_BEFORE_NATIVE = 8,
	OP_COMPLETE_CALL = 16, OP_SAVE_CHECK = 32, OP_SAVE_READY = 64, OP_LOAD_READY = 128, OP_POINTS = 255
};
enum OP_Kind { OP_MEMBER = 1, OP_STATIC = 2, OP_GETTER = 3, OP_SETTER = 4 };
enum OP_Action {
	OP_PASS = 0, OP_TRACK = 1, OP_REDIRECT = 2, OP_HANDLE = 3, OP_FAIL_CALL = 4,
	OP_HOLD = 5, OP_SKIP = 6, OP_REPLAY_VOID = 7, OP_DENY_SAVE = 8
};
enum OP_Outcome { OP_COMMIT = 1, OP_ROLLBACK = 2, OP_ABORTED = 3, OP_UNWIND = 4 };
enum OP_Write {
	OP_NO_WRITE = 0, OP_ASSIGNED = 1, OP_NO_DESTINATION = 2, OP_WRITE_FAILED = 3,
	OP_BAD_CALL = 4, OP_VOID_SLOT = 5
};
enum OP_Resume { OP_CONTINUE = 0, OP_EXIT_VOID = 1, OP_FORWARD = 2, OP_EXIT = 3 };
enum OP_ResumeFlags {
	OP_CAN_EXIT = 1, OP_CAN_FORWARD = 2, OP_CAN_EXIT_VOID = 4, OP_CALL_FAILED = 8
};
enum OP_Access { OP_ACCESS_INVALID = 0, OP_ACCESS_OK = 1, OP_ACCESS_BUSY = 2 };

#pragma pack(push, 8)
typedef struct OP_ScopeBegin {
	OP_Begin begin;
	uint64_t handle;
} OP_ScopeBegin;

typedef struct OP_Site {
	OP_Ticket ticket;
	const void* vm;
	const void* stack;
	const void* frame;
	const void* self;
	const void* type;
	const char* name;
	const void* args; /* contiguous BSScript::Variable */
	const void* callback;
	const void* function; /* IFunction */
	const void* value; /* return Variable for OP_COMPLETE_CALL */
	uint32_t point;
	uint32_t kind;
	uint32_t depth;
	uint32_t ip;
	uint32_t count;
	uint32_t opcode;
} OP_Site;

/* Only OP_COMPLETE_CALL with OP_CAP_CHECKED_RESUME. Flags are populated for settle. */
typedef struct OP_CompletionSite {
	OP_Site site;
	uint32_t next_ip;
	uint32_t resume_flags;
} OP_CompletionSite;

/* Only OP_RECEIVER from a provider with OP_CAP_RECEIVER_ORIGIN. */
typedef struct OP_ReceiverSite {
	OP_Site site;
	uint64_t send_return_pc;
	uint64_t send_handle;
} OP_ReceiverSite;

enum OP_BindingSource { OP_ATTACHED = 1, OP_CLEANUP = 2 };
typedef struct OP_Binding {
	void* object;
	uint64_t handle;
	uint32_t source;
	uint32_t reserved;
} OP_Binding;
typedef void (*OP_BindingVisit)(void* context, const OP_Binding* rows, uint32_t count, uint64_t generation);

typedef struct OP_Choice {
	uint64_t cookie;
	uint32_t target_ip; /* optional forward continuation in this caller, bit offset */
	uint32_t target_opcode;
	const void* receiver; /* retained by consumer through settle */
	const char* name;
	const void* static_type; /* ObjectTypeInfo for conversion to static */
	const void* args; /* optional replacement Variable array */
	uint32_t count;
	int32_t native_result; /* replay completed (0) or failed abort (4) */
	void* output; /* provider Variable, write only for OP_HANDLE */
	uint32_t target_kind; /* zero preserves the original kind unless static_type is supplied */
	uint32_t reserved;
} OP_Choice;

typedef struct OP_Controller {
	uint32_t size;
	uint32_t points;
	void* context;
	uint32_t (*select)(void*, const OP_Site*, OP_Choice*);
	uint32_t (*settle)(void*, uint64_t cookie, uint32_t outcome, int32_t result,
		const OP_Site* caller); /* caller only on completed OP_COMPLETE_CALL */
} OP_Controller;

typedef struct OP_VMSnapshot {
	uint64_t generation;
	uint32_t freeze_state;
	uint32_t frozen;
	uint32_t running;
	uint32_t latent;
	uint32_t registered_stack;
	uint32_t waiting_stack;
} OP_VMSnapshot;

typedef void (*OP_Visit)(void* context, void* object);
typedef void (*OP_GroupVisit)(void* context, void* const* objects, uint32_t count);
typedef void (*OP_StackVisit)(void* context, void* stack, const OP_Ticket* ticket);
typedef struct OP_ScriptView {
	const void* desc_table; /* const RE::BSScript::Internal::VDescTable* */
	const void* instructions; /* const RE::BSScript::ByteCode::PackedInstructionStream* */
} OP_ScriptView;
typedef void (*OP_MetadataVisit)(void* context);
typedef void (*OP_ResourceVisit)(void* context, void* const* objects, uint32_t object_count,
	void* const* arrays, uint32_t array_count);
/* One wait in one stack lifetime. Never persist this across a load. */
typedef struct OP_Wait {
	OP_Ticket ticket;
	uint64_t serial;
	uint64_t frame_identity;
	uint64_t function_identity;
} OP_Wait;

typedef struct OP_StackView {
	OP_Wait wait; /* serial == 0 outside a latent wait */
	const void* stack;
	const void* top; /* borrowed StackFrame chain, read only */
	uint32_t depth;
	uint32_t state;
	uint32_t freeze;
	uint32_t vm_freeze;
} OP_StackView;
typedef void (*OP_StacksVisit)(void* context, const OP_StackView* rows, uint32_t count);

typedef struct OP_API_V3 {
	OP_API_V2 v2;
	uint64_t (*control)(const OP_Controller*);
	uint32_t (*release_control)(uint64_t token);
	uint32_t (*visit_idle)(const void* vm, void* object, OP_Visit visit, void* context);
	uint32_t (*snapshot)(const void* vm, const void* stack, uint32_t id, OP_VMSnapshot* out);
	uint32_t (*visit_group)(const void* vm, void* const* objects, uint32_t count, OP_GroupVisit visit, void* context);
	uint32_t (*with_stack)(const void* vm, uint32_t id, OP_StackVisit visit, void* context);
	uint32_t (*visit_bindings)(const void* vm, uint32_t sources, OP_BindingVisit visit, void* context);
	uint32_t (*script_view)(const void* vm, const void* function, OP_ScriptView* out);
	uint32_t (*visit_metadata)(const void* vm, OP_MetadataVisit visit, void* context); /* compare with OP_ACCESS_OK */
	uint32_t (*visit_arrays)(const void* vm, void* const* arrays, uint32_t count, OP_GroupVisit visit, void* context);
	uint32_t (*visit_resources)(const void* vm, void* const* objects, uint32_t object_count,
		void* const* arrays, uint32_t array_count, OP_ResourceVisit visit, void* context);
	/* Null tickets with zero count enumerates all latent waits, including an empty result. */
	/* Both return OP_Access. Test for OP_ACCESS_OK, never truthiness. */
	uint32_t (*visit_stacks)(const void* vm, const OP_Ticket* tickets, uint32_t count, OP_StacksVisit visit, void* context);
	uint32_t (*return_latent)(const void* vm, const OP_Wait* wait, const void* value); /* const Variable* */
	/* Enter before the first unsafe change. OK returns a nonzero token. */
	uint32_t (*begin_change)(const void* vm, uint64_t generation, uint64_t* token);
	/* Release exactly once after stabilization or confirmed discard, even after generation change. */
	uint32_t (*end_change)(uint64_t token);
	/* Borrowed live IFunction. 1 only for a verified native, void, non-latent original.
	 * Requires OP_CAP_CHECKED_REPLAY and size through this field. */
	uint32_t (*can_replay_void)(const void* function);
	uint64_t capabilities2;
} OP_API_V3;
#pragma pack(pop)


typedef const OP_API* (*OP_GetAPI)(uint32_t abi);
#ifdef OP_BUILD_PROVIDER
__declspec(dllexport) const OP_API* GetOpenPapyrusAPI(uint32_t abi);
#else
const OP_API* GetOpenPapyrusAPI(uint32_t abi);
#endif

#ifdef __cplusplus
}
#endif
#endif
