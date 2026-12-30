#include "Storage.h"

#include "reference/BSScript/Util.h"

namespace Source::Storage
{
	void PostSaveMessage(const SaveContext& a_context, const char* a_message, RE::BSScript::ErrorLogger::Severity a_severity)
	{
		char message[0x400];
		Source::BSScript::FormatMessage(a_message, a_severity, message, sizeof(message));
		a_context.errorLogger->PostMessageBySeverity(message, a_severity);
	}

	void PostLoadMessage(const LoadContext& a_context, const char* a_message, RE::BSScript::ErrorLogger::Severity a_severity)
	{
		char message[0x400];
		Source::BSScript::FormatMessage(a_message, a_severity, message, sizeof(message));
		a_context.errorLogger->PostMessageBySeverity(message, a_severity);
	}
}
