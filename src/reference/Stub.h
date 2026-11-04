#pragma once

#define STUB_PENDING_RE() stl::report_and_fail(std::format("{} -> {} line {} has not been reversed!", __FILE__, __FUNCTION__, __LINE__));

#define CRASH_FOR_RE() this->linker = *reinterpret_cast<LinkerProcessor*>(-1);
