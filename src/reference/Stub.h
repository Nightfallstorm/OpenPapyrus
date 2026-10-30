#pragma once

/*
 * Stubs for different types of function, variables, etc. Each stub is essentially a TODO
 * for reversing/implementing the logic of the specified address
 */

#define GET_MACRO(_0, _1, _2, _3, _4, _5, _6, NAME, ...) NAME

#define MFUNC_0(prefix, suffix, addr, ret_type, clazz, name) \
	prefix ret_type name() suffix { \
	using func_t = decltype(&clazz::name); \
	static REL::Relocation<func_t> func{ REL::Offset(addr) }; \
    return func(this); \
}

#define MFUNC_1(prefix, suffix, addr, ret_type, clazz, name, type1) \
	prefix ret_type name(type1 _1) suffix { \
	using func_t = decltype(&clazz::name); \
	static REL::Relocation<func_t> func{ REL::Offset(addr) }; \
    return func(this, _1); \
}

#define MFUNC_2(prefix, suffix, addr, ret_type, clazz, name, type1, type2) \
	prefix ret_type name(type1 _1, type2 _2) suffix { \
	using func_t = decltype(&clazz::name); \
	static REL::Relocation<func_t> func{ REL::Offset(addr) }; \
    return func(this, _1, _2); \
}

#define MFUNC_3(prefix, suffix, addr, ret_type, clazz, name, type1, type2, type3) \
	prefix ret_type name(type1 _1, type2 _2, type3 _3) suffix { \
	using func_t = decltype(&clazz::name); \
	static REL::Relocation<func_t> func{ REL::Offset(addr) }; \
    return func(this, _1, _2, _3); \
}

#define MFUNC_4(prefix, suffix, addr, ret_type, clazz, name, type1, type2, type3, type4) \
	prefix ret_type name(type1 _1, type2 _2, type3 _3, type4 _4) suffix { \
	using func_t = decltype(&clazz::name); \
	static REL::Relocation<func_t> func{ REL::Offset(addr) }; \
    return func(this, _1, _2, _3, _4); \
}

#define MFUNC_5(prefix, suffix, addr, ret_type, clazz, name, type1, type2, type3, type4, type5) \
	prefix ret_type name(type1 _1, type2 _2, type3 _3, type4 _4, type5 _5) suffix { \
	using func_t = decltype(&clazz::name); \
	static REL::Relocation<func_t> func{ REL::Offset(addr) }; \
    return func(this, _1, _2, _3, _4, _5); \
}


#define MFUNC(prefix, suffix, addr, ret_type, clazz, name, ...) GET_MACRO(__VA_ARGS__ __VA_OPT__(,) NA, MFUNC_5, MFUNC_4, MFUNC_3, MFUNC_2, MFUNC_1, MFUNC_0)(prefix, suffix, addr, ret_type, clazz, name, __VA_ARGS__)
#define STUB_VFUNC(addr, ret_type, clazz, name, ...) MFUNC(, override, addr, ret_type, clazz, name, __VA_ARGS__)

#define CALL_0(addr, ret_type) REL::Relocation<ret_type (*)()>(REL::Offset(addr)).get()
#define CALL_1(addr, ret_type, type_1) REL::Relocation<ret_type (*)(type_1)>(REL::Offset(addr)).get()
#define CALL_2(addr, ret_type, type_1, type_2) REL::Relocation<ret_type (*)(type_1, type_2)>(REL::Offset(addr)).get()
#define CALL_3(addr, ret_type, type_1, type_2, type_3) REL::Relocation<ret_type (*)(type_1, type_2, type_3)>(REL::Offset(addr)).get()
#define CALL_4(addr, ret_type, type_1, type_2, type_3, type_4) REL::Relocation<ret_type (*)(type_1, type_2, type_3, type_4)>(REL::Offset(addr)).get()
#define CALL_5(addr, ret_type, type_1, type_2, type_3, type_4, type_5) REL::Relocation<ret_type (*)(type_1, type_2, type_3, type_4, type_5)>(REL::Offset(addr)).get()
#define CALL_6(addr, ret_type, type_1, type_2, type_3, type_4, type_5, type_6) REL::Relocation<ret_type (*)(type_1, type_2, type_3, type_4, type_5, type_6)>(REL::Offset(addr)).get()
#define CALL_7(addr, ret_type, type_1, type_2, type_3, type_4, type_5, type_6, type_7) REL::Relocation<ret_type (*)(type_1, type_2, type_3, type_4, type_5, type_6, type_7)>(REL::Offset(addr)).get()

#define CALL(addr, ret_type, ...) GET_MACRO(__VA_ARGS__ __VA_OPT__(,) CALL_7, CALL_6, CALL_5, CALL_4, CALL_3, CALL_2, CALL_1, CALL_0)(addr, ret_type, __VA_ARGS__)

#define STUB_PENDING_RE() stl::report_and_fail(std::format("{} -> {} line {} has not been reversed!", __FILE__, __FUNCTION__, __LINE__));

#define SKYRIM_VARIABLE(addr, ret_type) REL::Relocation<ret_type>(addr).get();

#define CRASH_FOR_RE() this->linker = *reinterpret_cast<LinkerProcessor*>(-1);

// Tracker for methods which are practically identical to original logic when comparing disassembly for source <-> original
#define RE_COMPLETE