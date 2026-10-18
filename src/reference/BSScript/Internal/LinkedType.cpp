#include "LinkedType.h"

#include "reference/Stub.h"

namespace Source::BSScript::Internal
{
	LinkedType::~LinkedType()
	{
		// TODO: Double-free found here (Skyrim dtor + our automatic C++ cleanup, manually clearing to prevent double-free but should fix properly!
		parentTypeInfo = nullptr;
		className = "";
		docString = "";
		autoStateName = "";
		// TODO: Hashmap deallocated here appear to break when clearing/dtoring manually
		BREADCRUMB()
		CALL(0x1287580, void, LinkedType*)(this);
	}
}