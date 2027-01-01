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

#if USE_REFERENCE_VM == false
// VM should be our VMInterface
void hook::SetWaitingOnLatentHook::thunk([[maybe_unused]] void* VM, const VMStackID a_stackID)
{
	Engine::BSScript::Internal::OpenVM::GetSingleton()->SetWaitingForLatent(a_stackID);
}
#endif