#pragma once
#include "PCH.h"

#include <atomic>
#include <mutex>
#include <vector>

// The base class declares its destructor but CLIB does not define it
inline RE::BSScript::IMemoryPagePolicy::~IMemoryPagePolicy() = default;

namespace Engine
{
	// DIVERGENCE: Stack memory policy. Vanilla hands out one small page per stack frame (fresh heap allocation + memset + free,
	// all behind one global lock), so a stack that is N frames deep owns N pages that every frame access has to search.
	// This policy instead gives each stack ONE large "slab" page, which `Stack::PushBlankFrame` fills frame after frame
	// (the tail rule), so a typical stack is a single page and a call/return needs no allocation at all. Slabs are recycled
	// through a cache of already zeroed pages, so even creating and ending a stack rarely touches the heap.
	class SlabMemoryPagePolicy final : public RE::BSScript::IMemoryPagePolicy
	{
	public:
		static constexpr std::uint32_t SLAB_PAGE_SIZE = 2048;

		// Hard cap on the bytes handed out (page data + headers). Allocations beyond it fail with `kOutOfMemory`, which suspends
		// the stack until memory frees up, exactly like vanilla's budget. Frames rebuilt by `LoadGame` (`kIgnoreMemoryLimit`)
		// are exempt so a save always loads. Sized for ~20,000 stack frames at 10 KB of slack each
		static constexpr std::size_t MAX_ALLOCATED_BYTES = 200ull * 1024 * 1024;

		// How many freed slabs are kept for reuse (8 MB). Slabs beyond that go back to the heap
		static constexpr std::size_t MAX_CACHED_SLABS = 4096;

		static_assert(SLAB_PAGE_SIZE % 16 == 0 && SLAB_PAGE_SIZE >= 0x40 + 16, "A slab must hold a frame header and at least one variable");

		static SlabMemoryPagePolicy& GetSingleton();

		SlabMemoryPagePolicy(const SlabMemoryPagePolicy&) = delete;
		SlabMemoryPagePolicy(SlabMemoryPagePolicy&&) = delete;
		SlabMemoryPagePolicy& operator=(const SlabMemoryPagePolicy&) = delete;
		SlabMemoryPagePolicy& operator=(SlabMemoryPagePolicy&&) = delete;

		// IMemoryPagePolicy
		std::uint32_t    MaximumPageSize() override;
		AllocationStatus AllocatePage(std::uint32_t a_pageSize, NewPageStrategy a_strategy, RE::BSTAutoPointer<RE::BSScript::MemoryPage>& a_newPage) override;
		AllocationStatus GetLargestAvailablePage(RE::BSTAutoPointer<RE::BSScript::MemoryPage>& a_newPage) override;
		void             DisposePage(RE::BSTAutoPointer<RE::BSScript::MemoryPage>& a_oldPage) override;

		/**
		 * Bytes of stack memory currently handed out to stacks (page data + 4 byte header per page).
		 * Pages that sit in the recycle cache are not counted.
		 */
		[[nodiscard]] std::size_t GetAllocatedBytes() const noexcept { return allocatedBytes.load(std::memory_order_relaxed); }

		/**
		 * Highest value `GetAllocatedBytes` has reached since startup
		 */
		[[nodiscard]] std::size_t GetPeakAllocatedBytes() const noexcept { return peakAllocatedBytes.load(std::memory_order_relaxed); }

	private:
		SlabMemoryPagePolicy();

		static RE::BSScript::MemoryPage* CreatePage(std::uint32_t a_pageSize);
		static void                      FreePage(RE::BSScript::MemoryPage* a_page);

		std::mutex                             lock;
		std::vector<RE::BSScript::MemoryPage*> freeSlabs;
		std::atomic<std::size_t>               allocatedBytes{ 0 };
		std::atomic<std::size_t>               peakAllocatedBytes{ 0 };
	};
}
