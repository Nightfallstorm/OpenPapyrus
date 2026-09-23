#include "ObjectTypeInfo.h"

namespace Source::BSScript
{
	ObjectTypeInfo::ObjectTypeInfo(const RE::BSFixedString& a_className)
	{
		name = a_className;
		parentTypeInfo = nullptr;
		docString = RE::BSFixedString();

		linkedValid = LinkValidState::kNotLinked;
		userFlagCount = 0;
		variableCount = 0;
		variableUserFlagCount = 0;
		initialValueCount = 0;
		propertyCount = 0;
		staticFunctionCount = 0;
		emptyStateMemberFunctionCount = 0;
		namedStateCount = 0;
		data = nullptr;
	}

	ObjectTypeInfo::~ObjectTypeInfo()
	{
		RE::BSScript::ObjectTypeInfo::~ObjectTypeInfo();
	}
}

