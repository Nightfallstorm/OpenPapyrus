#include "Storage.h"

#include "engine/BSScript/Util.h"

namespace Engine::Storage
{
	void PostSaveMessage(const SaveContext& a_context, const char* a_message, RE::BSScript::ErrorLogger::Severity a_severity)
	{
		char message[0x400];
		Engine::BSScript::FormatMessage(a_message, a_severity, message, sizeof(message));
		a_context.errorLogger->PostMessageBySeverity(message, a_severity);
	}

	void PostLoadMessage(const LoadContext& a_context, const char* a_message, RE::BSScript::ErrorLogger::Severity a_severity)
	{
		char message[0x400];
		Engine::BSScript::FormatMessage(a_message, a_severity, message, sizeof(message));
		a_context.errorLogger->PostMessageBySeverity(message, a_severity);
	}
}
