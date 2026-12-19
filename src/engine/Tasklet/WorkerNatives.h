#pragma once

namespace Engine::WorkerNatives
{
	/**
	 * Natives that tasklet workers run themselves instead of handing them to the update thread. See "Natives on workers" in the engine README
	 * This is a band-aid like `CompatibilityHelper`, to be removed once these natives have a proper fix or can opt in to tasklets themselves
	 * @param a_function a native that is registered as callable from tasklets
	 * @return true if the function is known to be safe outside of the frame loop
	 */
	[[nodiscard]] bool CanRunOnWorker(const RE::BSScript::IFunction* a_function);
}
