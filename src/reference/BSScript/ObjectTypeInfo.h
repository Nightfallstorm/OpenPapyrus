#pragma once

namespace Source::BSScript
{
	// Extender to provide additional functions outside of CLIB, not the full source
	class ObjectTypeInfo : public RE::BSScript::ObjectTypeInfo
	{
	public:
		explicit ObjectTypeInfo(const RE::BSFixedString& a_className);

		// Falls through to `RE::BSScript::ObjectTypeInfo` dtor
		~ObjectTypeInfo() = default;
	};
	static_assert(sizeof(ObjectTypeInfo) == sizeof(RE::BSScript::ObjectTypeInfo));
}

