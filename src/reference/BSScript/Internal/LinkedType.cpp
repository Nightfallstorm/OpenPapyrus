#include "LinkedType.h"

#include "reference/Stub.h"

namespace Source::BSScript::Internal
{
	LinkedType::~LinkedType()
	{
		// TODO: Hashmap deallocated here appear to break when clearing/dtoring manually
		CALL(0x1287580, void, LinkedType*)(this);
	}
}