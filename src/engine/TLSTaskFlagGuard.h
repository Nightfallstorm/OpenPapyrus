#pragma once
#include "RE/T/TLSData.h"

namespace Engine
{
	// Helper guard for methods that set this flag, as it appears to be used in a guard-like way
	class TLSTaskFlagGuard final
	{
	public:
		// TODO: Reverse what these flags even means, flags are used for memory allocation heaps so far
		enum TaskFlag
		{
			unk14 = 0x14, // Default
			unk15 = 0x15, // Tasklet
			unk16 = 0x16, // Objects & Arrays
			unk17 = 0x17, // Classes and Types
			unk18 = 0x18, // Handle->Object logic
			unk59 = 0x59
		};

		TLSTaskFlagGuard() = delete;

		explicit TLSTaskFlagGuard(const TaskFlag&) = delete;

		explicit TLSTaskFlagGuard(TaskFlag&& a_flag)
		{
			origFlag = RE::GetStaticTLSData()->taskFlag;
			RE::GetStaticTLSData()->taskFlag = a_flag;
		}

		[[nodiscard]] explicit TLSTaskFlagGuard(TaskFlag& a_flag) = delete;

		~TLSTaskFlagGuard()
		{
			RE::GetStaticTLSData()->taskFlag = origFlag;
		}

		TLSTaskFlagGuard& operator=(const TLSTaskFlagGuard&) = delete;

		TLSTaskFlagGuard& operator=(TLSTaskFlagGuard&&) = delete;

	private:
		std::uint32_t origFlag; // 0
	};
}
