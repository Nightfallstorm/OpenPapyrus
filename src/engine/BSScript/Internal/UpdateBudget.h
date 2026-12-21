#pragma once

#include <array>
#include <chrono>

namespace Engine::BSScript::Internal
{
	// DIVERGENCE: Array cleanup must reclaim an array before it can borrow time.
	// Scanning live entries alone can consume any allocation.
	class UpdateBudget
	{
	public:
		enum Queue : unsigned
		{
			Reset,
			Resume,
			Message,
			Arrays,
			Count
		};

		enum class Sweep : unsigned char
		{
			None,
			Wrapped,
			Emptied
		};

		struct Sample
		{
			std::chrono::duration<float, std::milli> elapsed;
			bool                                     pending;
			Sweep                                    sweep{ Sweep::None };
		};

		[[nodiscard]] float Share(Queue a_queue) const
		{
			return static_cast<float>(units[a_queue]) / kTotal;
		}

		void Advance(float a_budgetMS, std::array<Sample, Count> a_samples)
		{
			// A wrap vetoes growth now and on the next three active updates.
			auto& arrays = a_samples[Arrays];
			if (arrays.sweep != Sweep::None) {
				arrayCooldown = 3;
				arrays.pending = false;
			} else if (arrayCooldown) {
				--arrayCooldown;
				arrays.pending = false;
			}
			if (a_budgetMS <= 0.0f) {
				return;
			}

			const float step = a_budgetMS / kTotal;
			bool        quiet = true;
			bool        pending = false;
			for (unsigned i = 0; i < Count; ++i) {
				pending |= a_samples[i].pending;
				if (a_samples[i].pending || a_samples[i].elapsed.count() >= step * units[i]) {
					quiet = false;
				}
			}

			// After a wrap, offer one step even if the sweep used its whole slice.
			// An empty registry can donate its unused time normally.
			const bool wrapped = arrays.sweep == Sweep::Wrapped;
			if (quiet || (wrapped && !pending)) {
				for (unsigned i = 0; i < Count; ++i) {
					if ((quiet || i == Arrays) && units[i] > kDefault[i]) {
						unsigned to = Count;
						for (unsigned j = 0; j < Count; ++j) {
							if (units[j] < kDefault[j] && (to == Count || kDefault[j] - units[j] > kDefault[to] - units[to])) {
								to = j;
							}
						}
						if (to != Count) {
							--units[i];
							++units[to];
						}
					}
				}
				return;
			}

			// Each backlogged queue may borrow one whole unused step. Rotate the
			// first recipient when there is only enough slack for one queue.
			bool           offer = wrapped && units[Arrays] > kFloor;
			const unsigned start = first;
			for (unsigned n = 0; n < Count; ++n) {
				const auto to = (start + n) % Count;
				if (!a_samples[to].pending) {
					continue;
				}

				unsigned from = Count;
				if (offer) {
					offer = false;
					from = Arrays;
				} else {
					for (unsigned i = 0; i < Count; ++i) {
						const auto& sample = a_samples[i];
						if ((wrapped && i == Arrays) || sample.pending || units[i] <= kFloor || sample.elapsed.count() > (units[i] - 1) * step) {
							continue;
						}
						if (from == Count || sample.elapsed * units[from] < a_samples[from].elapsed * units[i]) {
							from = i;
						}
					}
				}
				if (from == Count) {
					break;
				}
				--units[from];
				++units[to];
				first = (to + 1) % Count;
			}
		}

	private:
		// One unit is 0.25 percentage points. Object cleanup keeps the remaining 5%.
		static constexpr unsigned                    kTotal = 400;
		static constexpr unsigned                    kFloor = 20;
		static constexpr std::array<unsigned, Count> kDefault{ 20, 60, 280, 20 };
		std::array<unsigned, Count>                  units = kDefault;
		unsigned                                     first = 0;
		unsigned                                     arrayCooldown = 0;
	};
}
