#pragma once

#include "RE/B/BSFixedString.h"

namespace Source::BSScript
{
	using namespace RE;

	class IObjectProcessor
	{
	public:
		virtual ~IObjectProcessor() = default;  // 00

		// add
		virtual IObjectProcessor* Clone() = 0;                                   // 01
		virtual void              SetLoader(RE::BSScript::ILoader* a_loader) = 0;              // 02
		virtual bool              Process(const BSFixedString& a_className) = 0; // 03
	};
	static_assert(sizeof(IObjectProcessor) == 0x8);
}
