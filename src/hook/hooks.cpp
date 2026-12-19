#include "hooks.h"

using namespace RE;

namespace
{
	BSTStaticFreeList<BSTSmartPointer<SkyrimScript::DelayFunctor>, 0x4000> renderSafeFunctorPool1;
	BSTStaticFreeList<BSTSmartPointer<SkyrimScript::DelayFunctor>, 0x4000> renderSafeFunctorPool2;
	BSTStaticFreeList<BSTSmartPointer<SkyrimScript::DelayFunctor>, 0x4000> postRenderFunctorPool1;
	BSTStaticFreeList<BSTSmartPointer<SkyrimScript::DelayFunctor>, 0x4000> postRenderFunctorPool2;
}

// Replace the `512` static render pools with our `16,384` pools. The `512` render pools have no fallover, so any additional delay functors would silently fail
// such as `RemoveItem`
// A dynamic pool, from current analysis, proves too difficult to be effective/certain.
// At 16,384 entries, it should handle even the heaviest parallelize real-world modlists while only costing ~1-4MB when fully filled
SkyrimVM* hook::SkyrimVMCtorHook::thunk(SkyrimVM* a_skyrimVM)
{
	const stl::scope_exit swapPools{ [&]() noexcept {
		logger::info("Swapping out SkyrimVM render pools with larger ones");
		::new (static_cast<void*>(&a_skyrimVM->GetRuntimeData2().renderSafeFunctorQueue1)) BSTCommonLLMessageQueue(&renderSafeFunctorPool1);
		::new (static_cast<void*>(&a_skyrimVM->GetRuntimeData2().renderSafeFunctorQueue2)) BSTCommonLLMessageQueue(&renderSafeFunctorPool2);
		::new (static_cast<void*>(&a_skyrimVM->GetRuntimeData2().postRenderFunctorQueue1)) BSTCommonLLMessageQueue(&postRenderFunctorPool1);
		::new (static_cast<void*>(&a_skyrimVM->GetRuntimeData2().postRenderFunctorQueue2)) BSTCommonLLMessageQueue(&postRenderFunctorPool2);
		logger::info("Render pools swapped!");
	} };
	return func(a_skyrimVM);
}

#ifndef ENABLE_SKYRIM_VR
BSScript::StringPage* hook::StringPageHook::thunk(PageQueue* a_pages)
{
	// The length of a saved string is 16 bit, so this holds the longest one and its terminator
	constexpr std::size_t kStringSpace = 0x10000;
	static_assert(sizeof(PageQueue::Chunk) == 0x1018);

	// The original takes the new page from the free list first, which nothing else fills. The string space follows the chunk, so it is freed with it
	const auto chunk = static_cast<PageQueue::Chunk*>(a_pages->heap->Allocate(sizeof(PageQueue::Chunk) + kStringSpace, alignof(PageQueue::Chunk)));
	if (chunk != nullptr) {
		chunk->next = a_pages->freeList;
		a_pages->freeList = chunk;
	}

	const auto page = func(a_pages);
	if (chunk != nullptr && page == chunk->items) {
		page->cursor = reinterpret_cast<char*>(chunk + 1);
		page->limit = page->cursor + kStringSpace;
	}
	return page;
}

void hook::StringPageHook::Install()
{
	// `ReadableStringTable::Init`. It is the only caller of the function that adds a page, and calls it twice (first page, page full)
	const REL::Relocation<std::uintptr_t> init{ RELOCATION_ID(97931, 104661) };
	constexpr std::size_t                 kScanSize = 0x3C0;
	constexpr std::size_t                 kCallSize = 5;

	const auto text = REL::Module::get().segment(REL::Segment::textx);

	// The function that adds a page allocates a chunk of 0x1018 bytes and links it at 0x1010
	const auto addsPage = [&](std::uintptr_t a_function) {
		constexpr std::size_t kBodySize = 0xA0;
		if (a_function < text.address() || a_function + kBodySize > text.address() + text.size()) {
			return false;
		}
		const std::string_view body{ reinterpret_cast<const char*>(a_function), kBodySize };
		return body.contains("\x18\x10\x00\x00"sv) && body.contains("\x10\x10\x00\x00"sv) && body.contains("\x08\x10\x00\x00"sv);
	};

	std::vector<std::uintptr_t> calls;
	for (auto address = init.address(); address < init.address() + kScanSize; ++address) {
		if (*reinterpret_cast<const std::uint8_t*>(address) == 0xE8 && addsPage(address + kCallSize + *reinterpret_cast<const std::int32_t*>(address + 1))) {
			calls.push_back(address);
		}
	}

	if (calls.size() != 2) {
		logger::warn("StringPageHook found {} of 2 calls, saves with very long strings can still crash while loading", calls.size());
		return;
	}

	for (const auto call : calls) {
		util::write_thunk_call<StringPageHook>(call);
		logger::info("StringPageHook hooked at offset {:x}", call - REL::Module::get().base());
	}
}
#endif