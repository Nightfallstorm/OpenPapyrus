#pragma once
#include <exception>

#include <atomic>
#include <cstdint>

#include "RE/B/BSTSmartPointer.h"
#include "RE/I/IFunction.h"
#include "RE/S/Stack.h"

// Non-tasklet natives normally queue up and wait for the next `Update` window to process, then the next `Tasklet` window to continue execution
// Causing a great slowdown of one entire frame per non-tasklet native call.
// With TaskletManager, tasklets run continuously, even within the `Update` window under separate threads. `UpdateWindow` facilitates a handoff between
// a tasklet and the `Update` serving thread when the window is open, allowing `Update` to server far, far more native calls in a frame than it would
// in vanilla.
//
// Essentially, this allows scripts to do a "burst" run within the `Update` window of a frame, running non-tasklet, non-latent natives back-to-back for
// as long as the CPU can keep processing them until the papyrus budget runs out (default 1ms).
// NOTE: Non-tasklet natives *must* run in the `Update` thread. Testing showed no amount of locking/synchronization will allow non-tasklet natives to run
// in worker threads, even within the `Update` window, without crashes for specific calls. They MUST be handed off to `Update` thread to complete successfully
namespace Engine::BSScript::Internal::UpdateWindow
{
	// Not 100% to give some grace for slow natives and type unloading, minimizing frame spikes
	inline constexpr double kRemainingBudgetFraction = 0.95;

	// Maximum time to wait on new requests before stopping early, so we don't waste the entire budget for no reason
	inline constexpr std::int64_t kMaxIdleMicroseconds = 50;

	inline constexpr std::uint32_t kMinPauses = 8;
	inline constexpr std::uint32_t kMaxPauses = 512;

	// Worker spin before it falls back to a kernel wait. Hand-over cost is ~1 us, so a short native is always caught while spinning
	inline constexpr std::uint32_t kWorkerSpinPauses = 256;

	// A native call handed to the update thread. Lives on the worker's stack: the worker does not leave until `state` is kDone
	struct Request
	{
		static constexpr std::uint32_t kPending = 0;
		static constexpr std::uint32_t kDone = 1;
		static constexpr std::uint32_t kSleeping = 2;  // worker went to sleep on `state`, the server must notify

		const RE::BSTSmartPointer<RE::BSScript::Stack>& stack;
		RE::BSScript::IFunction*                        function;
		RE::BSScript::IFunction::CallResult             result{};
		Request*                                        next{ nullptr };  // link while queued, only touched before the push and after the pop
		std::atomic<std::uint32_t>                      state{ kPending };
		bool held{};  // Published with result to the requesting worker
		std::exception_ptr failure{};  // DIVERGENCE: propagate native exceptions to the requesting worker
	};

	// Closed, this indicates the request window is not open and will not be seen
	inline Request* Closed() noexcept
	{
		return reinterpret_cast<Request*>(std::uintptr_t{ 1 });
	}
}
