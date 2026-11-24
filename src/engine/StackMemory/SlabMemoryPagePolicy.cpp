#include "SlabMemoryPagePolicy.h"

#include "engine/TLSTaskFlagGuard.h"

namespace
{
	using RE::BSScript::MemoryPage;

	// Heap block of a page: data plus the 4 byte `pageSize` header
	constexpr std::size_t BlockBytes(std::uint32_t a_pageSize)
	{
		return static_cast<std::size_t>(a_pageSize) + sizeof(MemoryPage);
	}

	// Takes the page out of the pointer WITHOUT freeing it (BSTAutoPointer has no release, and its destructor would `delete` the page)
	MemoryPage* TakePage(RE::BSTAutoPointer<MemoryPage>& a_pointer)
	{
		const auto page = a_pointer.get();
		std::construct_at(&a_pointer);  // re-initialize to null; the old value is deliberately not destroyed
		return page;
	}
}

namespace Engine
{
	SlabMemoryPagePolicy& SlabMemoryPagePolicy::GetSingleton()
	{
		static auto* instance = new SlabMemoryPagePolicy();
		return *instance;
	}

	SlabMemoryPagePolicy::SlabMemoryPagePolicy()
	{
		freeSlabs.reserve(MAX_CACHED_SLABS);
		logger::info("Stack memory policy: {} byte slab pages, {} byte cap, up to {} cached slabs"sv, SLAB_PAGE_SIZE, MAX_ALLOCATED_BYTES, MAX_CACHED_SLABS);
	}

	std::uint32_t SlabMemoryPagePolicy::MaximumPageSize()
	{
		// Any request is served as a single page; there is no maximum
		return std::numeric_limits<std::uint32_t>::max();
	}

	SlabMemoryPagePolicy::AllocationStatus SlabMemoryPagePolicy::AllocatePage(std::uint32_t a_pageSize, NewPageStrategy a_strategy, RE::BSTAutoPointer<MemoryPage>& a_newPage)
	{
		// Like vanilla: a page the caller still holds is given back first
		if (a_newPage) {
			DisposePage(a_newPage);
		}

		// Small requests all share one size so the page can later be recycled, anything bigger gets exactly what it asked for
		const std::uint32_t pageSize = a_pageSize <= SLAB_PAGE_SIZE ? SLAB_PAGE_SIZE : a_pageSize;
		const std::size_t   block = BlockBytes(pageSize);

		MemoryPage* page = nullptr;
		{
			std::lock_guard lk(lock);

			const auto allocated = allocatedBytes.load(std::memory_order_relaxed);
			if (a_strategy != NewPageStrategy::kIgnoreMemoryLimit && allocated + block > MAX_ALLOCATED_BYTES) {
				return AllocationStatus::kOutOfMemory;
			}

			// Reserve the bytes now so concurrent callers cannot all pass the cap check at once
			const auto total = allocated + block;
			allocatedBytes.store(total, std::memory_order_relaxed);
			if (total > peakAllocatedBytes.load(std::memory_order_relaxed)) {
				peakAllocatedBytes.store(total, std::memory_order_relaxed);
			}

			if (pageSize == SLAB_PAGE_SIZE && !freeSlabs.empty()) {
				page = freeSlabs.back();
				freeSlabs.pop_back();
			}
		}

		// Heap work stays outside the lock
		if (!page) {
			page = CreatePage(pageSize);
			if (!page) {
				std::lock_guard lk(lock);
				allocatedBytes.store(allocatedBytes.load(std::memory_order_relaxed) - block, std::memory_order_relaxed);
				return AllocationStatus::kFailed;
			}
		}

		a_newPage.reset(page);
		return AllocationStatus::kSuccess;
	}

	SlabMemoryPagePolicy::AllocationStatus SlabMemoryPagePolicy::GetLargestAvailablePage(RE::BSTAutoPointer<MemoryPage>& a_newPage)
	{
		// Vanilla's fallback after a failed allocation hands out whatever budget is left. Here a failed allocation means the cap
		// is reached (or the heap is exhausted), so there is no partial page worth returning: wait for memory instead
		if (a_newPage) {
			DisposePage(a_newPage);
		}
		return AllocationStatus::kOutOfMemory;
	}

	void SlabMemoryPagePolicy::DisposePage(RE::BSTAutoPointer<MemoryPage>& a_oldPage)
	{
		if (!a_oldPage) {
			return;
		}

		const auto page = TakePage(a_oldPage);
		const auto pageSize = page->pageSize;
		const auto block = BlockBytes(pageSize);
		const bool isSlab = pageSize == SLAB_PAGE_SIZE;

		if (isSlab) {
			// A recycled page must be zero-filled when it is handed out again. Done here, while the page is still in cache
			std::memset(page->buf, 0, pageSize);
		}

		{
			std::lock_guard lk(lock);

			const auto allocated = allocatedBytes.load(std::memory_order_relaxed);
			allocatedBytes.store(allocated > block ? allocated - block : 0, std::memory_order_relaxed);

			if (isSlab && freeSlabs.size() < MAX_CACHED_SLABS) {
				freeSlabs.push_back(page);
				return;
			}
		}

		FreePage(page);
	}

	MemoryPage* SlabMemoryPagePolicy::CreatePage(std::uint32_t a_pageSize)
	{
		const TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		const auto page = RE::malloc<MemoryPage>(BlockBytes(a_pageSize));
		if (!page) {
			return nullptr;
		}

		page->pageSize = a_pageSize;
		std::memset(page->buf, 0, a_pageSize);
		return page;
	}

	void SlabMemoryPagePolicy::FreePage(MemoryPage* a_page)
	{
		const TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		RE::free(a_page);
	}
}
