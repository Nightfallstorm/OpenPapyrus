#include "Util.h"

#include "Internal/ScriptFunction.h"
#include "reference/Stub.h"
#include "reference/TLSTaskFlagGuard.h"

#undef GetObject

namespace
{
	// the engine's three global strings - FILL IN from the binary
	constexpr std::string_view kStackFormat = "%s: %s\nstack:";                // data_141e0db38 - the header format, its length (13) is the reserved overhead
	constexpr std::string_view kTruncationMarker = "\n\t<truncated stack>";    // data_141e0db30 - 19 characters
	constexpr const char*      kNoStackLine = "<empty stack>";                 // 0x1431D0870

	constexpr const char* kEmptyStackTrace = "<empty stack>";   // data_1431d0938
	constexpr const char* kUnknownLineNumber = "?";             // data_1417604a8, confirmed by the vanilla log

	constexpr const char* kStackStateNames[] = {
		"Running",                                    // kRunning
		"Finished",                                   // kFinished
		"Waiting on memory",                          // kWaitingOnMemory
		"Waiting on latent function",                 // kWaitingOnLatentFunction
		"Waiting on other stack for call",            // kWaitingOnOtherStackForCall
		"Waiting on other stack for return",          // kWaitingOnOtherStackForReturn
		"Waiting on other stack for return - no pop", // kWaitingOnOtherStackForReturnNoPop
		"Retry return - no pop",                      // kRetryReturnNoPop
		"Retry call",                                 // kRetryCall
	};
	constexpr const char* kInvalidStackState = "<invalid stack state>";

	constexpr const char* kFreezeStateNames[4] = { "Unfrozen", "Freezing", "Frozen", "<invalid freeze state>" };
	constexpr const char* kStackTypeNames[4] = { "Normal", "Property Initialization", "Initialization Event", "<invalid stack type>" };

	// State_GetEnumString (0x1247DB0), a table lookup over the nine states
	[[nodiscard]] const char* GetStackStateName(RE::BSScript::Stack::State a_state)
	{
		const auto index = static_cast<std::uint32_t>(a_state);
		return index < std::size(kStackStateNames) ? kStackStateNames[index] : kInvalidStackState;
	}

	// sub_141240810 - severity name; values outside 0-4 leave the engine's output untouched, i.e. empty
	[[nodiscard]] std::string_view GetSeverityName(std::int32_t a_severity)
	{
		switch (a_severity) {
		case 0:
			return "info";
		case 1:
			return "warning";
		case 2:
			return "error";
		case 3:
			return "fatal";
		case 4:
			return "invalid severity";
		default:
			return {};
		}
	}

	// BSScript::FormatError_141240A50 (ID 97701)
	void FormatError(RE::BSScript::Stack* a_stack, const char* a_rawMessage, RE::BSScript::ErrorLogger::Severity a_severity, char* a_out, std::uint32_t a_maxSize)
	{
		if (!a_out) {
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		const std::string_view severityName = GetSeverityName(static_cast<std::int32_t>(a_severity));

		const std::size_t overhead = kStackFormat.size() + kTruncationMarker.size() + std::strlen(severityName.data());
		if (a_maxSize < overhead) {
			if (a_maxSize > 0) {
				a_out[0] = 0;
			}
			return;
		}

		// shorten the raw message so the header and both reserved strings still fit
		const std::size_t maxRaw = a_maxSize - overhead;
		std::string       rawMessage(a_rawMessage);
		if (rawMessage.size() >= maxRaw) {
			rawMessage.resize((std::min)(maxRaw, std::size_t{ 0x3FF }));
		}
		std::snprintf(a_out, a_maxSize, "%s: %s\nstack:", severityName.data(), rawMessage.c_str());
		static_assert(kStackFormat.size() == 13);

		RE::BSScrapArray<RE::BSFixedString> lines;
		if (a_stack) {
			Source::BSScript::BuildStackTrace(a_stack, lines); // CALL(0x1244A90, void, RE::BSScript::Stack*, RE::BSScrapArray<RE::BSFixedString>*)(a_stack, &lines);  // sub_141244A90 - unseen
		} else {
			lines.push_back(RE::BSFixedString(kNoStackLine));
		}

		const std::size_t limit = a_maxSize - kTruncationMarker.size();
		std::size_t       length = std::strlen(a_out);
		bool              full = length >= limit;

		for (const auto& line : lines) {
			if (full) {
				break;
			}
			length += 2;
			full = length >= limit;
			if (!full) {
				strcat_s(a_out, a_maxSize, "\n\t");
				length += std::strlen(line.c_str());
				full = length >= limit;
				if (!full) {
					strcat_s(a_out, a_maxSize, line.c_str());
				}
			}
		}

		if (full && std::strlen(a_out) < limit) {
			strcat_s(a_out, a_maxSize, kTruncationMarker.data());
		}
	}
}

namespace Source::BSScript
{
	class IVirtualMachine;

	void FormatAndPostError(RE::BSScript::ErrorLogger* a_logger, const RE::BSTSmartPointer<RE::BSScript::Stack>& a_stack, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...)
	{
		constexpr auto MAX_MESSAGE_SIZE = 0x400;
		char rawMessage[MAX_MESSAGE_SIZE];
		char formattedMessage[MAX_MESSAGE_SIZE];

		va_list args;
		va_start(args, format);
		vsnprintf(rawMessage, sizeof(rawMessage), format, args);
		va_end(args);

		FormatError(a_stack.get(), rawMessage, a_severity, formattedMessage, MAX_MESSAGE_SIZE); // CALL(REL::VariantID(97701, 104444, 0x12a1560).offset(), void, RE::BSScript::Stack* a_stack, char*, RE::BSScript::ErrorLogger::Severity a_severity, char*, size_t)(a_stack.get(), rawMessage, a_severity, formattedMessage, MAX_MESSAGE_SIZE);
		a_logger->PostErrorImpl(formattedMessage, a_severity);
	}

	void FormatAndPostError(RE::BSScript::ErrorLogger* a_logger, RE::BSScript::Stack* a_stack, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...)
	{
		constexpr auto MAX_MESSAGE_SIZE = 0x400;
		char rawMessage[MAX_MESSAGE_SIZE];
		char formattedMessage[MAX_MESSAGE_SIZE];

		va_list args;
		va_start(args, format);
		vsnprintf(rawMessage, sizeof(rawMessage), format, args);
		va_end(args);

		FormatError(a_stack, rawMessage, a_severity, formattedMessage, MAX_MESSAGE_SIZE); // CALL(REL::VariantID(97701, 104444, 0x12a1560).offset(), void, RE::BSScript::Stack* a_stack, char*, RE::BSScript::ErrorLogger::Severity a_severity, char*, size_t)(a_stack.get(), rawMessage, a_severity, formattedMessage, MAX_MESSAGE_SIZE);
		a_logger->PostErrorImpl(formattedMessage, a_severity);
	}

	void FormatAndPostErrorNoStack(RE::BSScript::ErrorLogger* a_logger, RE::BSScript::ErrorLogger::Severity a_severity, const char* format, ...)
	{
		constexpr auto MAX_MESSAGE_SIZE = 0x400;
		char message[MAX_MESSAGE_SIZE];

		va_list args;
		va_start(args, format);
		vsnprintf(message, sizeof(message), format, args);
		va_end(args);

		a_logger->PostErrorImpl(message, a_severity);
	}

	// TODO: Could be part of `Variable`/`TypeInfo` instead of here in utils
	bool FormatTypeName(const RE::BSScript::TypeInfo& a_type, RE::BSFixedString& a_outTypeName)
	{
		switch (a_type.GetUnmangledRawType()) {
		case RE::BSScript::TypeInfo::RawType::kNone:
		{
			a_outTypeName = "None";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kObject:
		{
			auto typeInfo = a_type.GetTypeInfo();
			if (typeInfo != nullptr) {
				a_outTypeName = typeInfo->name;
			} else {
				a_outTypeName = "<bad_type>";
			}
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kString:
		{
			a_outTypeName = "String";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kInt:
		{
			a_outTypeName = "Int";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kFloat:
		{
			a_outTypeName = "Float";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kBool:
		{
			a_outTypeName = "Bool";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kNoneArray:
		{
			a_outTypeName = "<bad_type>";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kObjectArray:
		{
			auto typeInfo = a_type.GetTypeInfo();
			if (typeInfo != nullptr) {
				a_outTypeName = typeInfo->name;
			} else {
				a_outTypeName = "<bad_type>";
			}
			a_outTypeName = std::string(a_outTypeName) + "[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kStringArray:
		{
			a_outTypeName = "String[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kIntArray:
		{
			a_outTypeName = "Int[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kFloatArray:
		{
			a_outTypeName = "Float[]";
			return true;
			break;
		}
		case RE::BSScript::TypeInfo::RawType::kBoolArray:
		{
			a_outTypeName = "Bool[]";
			return true;
			break;
		}
		default:
		{
			a_outTypeName = "<bad_type>";
			return false;
			break;
		}
		}
	}

	bool FormatVariableTypeName(const RE::BSScript::Variable& a_variable, RE::BSFixedString& a_outTypeName)
	{
		return FormatTypeName(a_variable.GetType(), a_outTypeName);
	}

	namespace
	{
		constexpr const char* kNoneText = "None";                  // 0x141E0DB00
		constexpr const char* kNullArrayText = "[]";               // 0x141E0DB08
		constexpr const char* kTrueText = "True";                  // 0x141E0DB10
		constexpr const char* kFalseText = "False";                // 0x141E0DB18
		constexpr const char* kUnknownTypeText = "<unknown type>"; // 0x141E0DB20
		constexpr const char* kNullStringText = "\"\"";            // 0x141E0DB28
	}

	// Array::FormatElements (0x1241E90) - "[a, b, ...]" fitted into a_bufferSize bytes
	static void FormatArrayElements(RE::BSScript::Array* a_array, char* a_buffer, std::uint32_t a_bufferSize, bool a_omitObjectType)
	{
		if (a_bufferSize < 6) {
			return;
		}
		if (a_bufferSize == 6) {
			strcpy_s(a_buffer, a_bufferSize, "[...]");
			return;
		}

		RE::BSSpinLockGuard guard(a_array->getLock());

		a_buffer[0] = '[';
		char* destination = a_buffer + 1;
		*destination = 0;
		std::uint32_t remaining = a_bufferSize - 6;

		RE::MemoryManager::AutoScrapBuffer<char> scratch(a_bufferSize, 8);  // each element's text
		char*                                    elementText = scratch.get();

		const auto count = a_array->size();
		for (std::uint32_t i = 0; i < count; ++i) {
			FormatVariableValueName((*a_array)[i], elementText, a_bufferSize, true, a_omitObjectType);
			const auto length = static_cast<std::uint32_t>(std::strlen(elementText));

			const std::uint32_t room = remaining - (i == count - 1 ? 2u : 7u);
			const bool          truncated = (i != 0 ? 2u : 0u) + length >= room;

			if (i != 0) {
				strcpy_s(destination, remaining, ", ");
				remaining -= 2;
				destination += 2;
			}

			if (truncated) {
				strcpy_s(destination, remaining, "...");
				remaining -= 3;
				destination += 3;
				break;
			}

			strcpy_s(destination, remaining, elementText);
			remaining -= length;
			destination += length;
		}

		*destination++ = ']';
		*destination = 0;  // the engine leaves the byte after ']' untouched
	}

	// Variable::FormatValue (0x1236A10)
	void FormatVariableValueName(const RE::BSScript::Variable& a_variable, char* a_buffer, size_t a_bufferSize, bool a_quoteStrings, bool a_omitObjectType)
	{
		using RawType = RE::BSScript::TypeInfo::RawType;

		if (a_buffer == nullptr || a_bufferSize == 0) {
			return;
		}

		const auto size = static_cast<std::uint32_t>(a_bufferSize);
		const auto last = size - 1;
		const auto copy = [&](const char* a_text) { strncpy_s(a_buffer, std::size_t{ last } + 1, a_text, last); };

		switch (a_variable.GetType().GetUnmangledRawType()) {
		case RawType::kNone:
			copy(kNoneText);
			break;
		case RawType::kObject:
			{
				const auto object = a_variable.GetObject();
				if (object == nullptr) {
					copy(kNoneText);
					break;
				}

				RE::BSFixedString handleName;
				RE::BSScript::Object::ObjectHandleRef::GetHandlePolicy()->ConvertHandleToString(object->GetHandle(), handleName);
				if (!a_omitObjectType) {
					std::snprintf(a_buffer, size, "[%s <%s>]", object->type->name.c_str(), handleName.c_str());
				} else {
					copy(handleName.c_str());
				}
				break;
			}
		case RawType::kString:
			{
				const std::string text(a_variable.GetString());
				if (!a_quoteStrings) {
					copy(text.c_str());
				} else if (size >= 3) {
					if (text.empty()) {
						copy(kNullStringText);  // the engine tests for a null BSFixedString here
					} else if (const auto maxCount = std::size_t{ size } - 3; text.size() <= maxCount) {
						std::snprintf(a_buffer, size, "\"%s\"", text.c_str());
					} else {
						a_buffer[0] = '"';
						strncpy_s(a_buffer + 1, maxCount + 1, text.c_str(), maxCount);
						a_buffer[size - 2] = '"';
					}
				}
				break;
			}
		case RawType::kInt:
			std::snprintf(a_buffer, size, "%d", a_variable.GetSInt());
			break;
		case RawType::kFloat:
			std::snprintf(a_buffer, size, "%f", static_cast<double>(a_variable.GetFloat()));
			break;
		case RawType::kBool:
			copy(a_variable.GetBool() ? kTrueText : kFalseText);
			break;
		case RawType::kObjectArray:
		case RawType::kStringArray:
		case RawType::kIntArray:
		case RawType::kFloatArray:
		case RawType::kBoolArray:
			{
				const auto array = a_variable.GetArray();
				if (array == nullptr) {
					copy(kNullArrayText);
				} else {
					FormatArrayElements(array.get(), a_buffer, size, a_omitObjectType);
				}
				break;
			}
		default:
			copy(kUnknownTypeText);
			break;
		}

		a_buffer[last] = 0;
	}

	// "[<handle string>]." for a real (non-array) object, "<unknown self>." otherwise
	[[nodiscard]] static std::string DescribeSelf(const RE::BSScript::Variable& a_self)
	{
		const auto object = a_self.IsObject() ? a_self.GetObject() : nullptr;
		if (object == nullptr) {
			return "<unknown self>.";
		}

		RE::BSFixedString handleName;
		RE::BSScript::Object::ObjectHandleRef::GetHandlePolicy()->ConvertHandleToString(object->GetHandle(), handleName);
		return std::format("[{}].", handleName.c_str());
	}

	[[nodiscard]] static std::string DescribeType(const RE::BSScript::ObjectTypeInfo* a_type)
	{
		return a_type != nullptr ? std::format("{}.", a_type->name.c_str()) : std::string("<unknown object>.");
	}

	void BuildStackTrace(RE::BSScript::Stack* a_stack, RE::BSScrapArray<RE::BSFixedString>& a_lines)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		a_lines.clear();

		if (a_stack->frames == 0) {
			a_lines.push_back(RE::BSFixedString(kEmptyStackTrace));  // 0x1431D0938
			return;
		}

		a_lines.reserve(a_stack->frames);

		for (auto* frame = a_stack->top; frame != nullptr; frame = frame->previousFrame) {
			std::string text;

			// self: only a real (non-array) object has a handle string
			text += DescribeSelf(frame->self);
			text += DescribeType(frame->owningObjectType.get());

			if (const auto& function = frame->owningFunction; function != nullptr) {
				text += function->GetName().c_str();
				text += "() - \"";
				text += function->GetSourceFilename().c_str();
				text += "\" Line ";

				std::uint32_t lineNumber = 0;
				if (function->TranslateIPToLineNumber(frame->instructionPointer, lineNumber)) {
					text += std::to_string(lineNumber);
				} else {
					text += kUnknownLineNumber;  // 0x1417604A8
				}
			} else {
				text += "<unknown function>() - \"unknown source\" Line ?";
			}

			text.resize((std::min)(text.size(), std::size_t{ 0x3FF }));  // the engine builds the line in a 0x400-byte buffer
			a_lines.push_back(RE::BSFixedString(text.c_str()));
		}
	}

	void DumpStackDebugInfo(RE::BSScript::Stack* a_stack, RE::BSScript::Internal::IFuncCallQuery* a_query, RE::BSScript::ErrorLogger* a_logger)
	{
		using Severity = RE::BSScript::ErrorLogger::Severity;

		DumpBaseStackDebugInfo(a_stack, a_logger); // CALL(0x12469E0, void, RE::BSScript::Stack*, RE::BSScript::ErrorLogger*)(a_stack, a_logger);  // Stack::DumpBaseDebugInfo

		if (a_query == nullptr) {
			return;
		}

		RE::BSScript::Internal::IFuncCallQuery::CallType callType{};
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectType = nullptr;
		RE::BSFixedString                                 functionName;
		RE::BSScript::Variable                            self;
		RE::BSScrapArray<RE::BSScript::Variable>          args;

		if (!a_query->GetFunctionCallInfo(callType, objectType, functionName, self, args)) {
			return;
		}

		std::string line = "\t\t" + DescribeSelf(self) + DescribeType(objectType.get()) + functionName.c_str() + "() - (requested call)";
		line.resize((std::min)(line.size(), std::size_t{ 0x3FF }));
		a_logger->PostErrorImpl(line.c_str(), Severity::kInfo);

		for (std::uint32_t i = 0; i < args.size(); ++i) {
			char value[0x3F0];
			FormatVariableValueName(args[i], value, 0x3E2, true, false);

			char message[0x400];
			std::snprintf(message, sizeof(message), "\t\t\t[param %d]: %s", static_cast<int>(i), value);
			a_logger->PostErrorImpl(message, Severity::kInfo);
		}
	}

	void DumpBaseStackDebugInfo(RE::BSScript::Stack* a_stack, RE::BSScript::ErrorLogger* a_logger)
	{
		using Severity = RE::BSScript::ErrorLogger::Severity;
		using Stack = RE::BSScript::Stack;

		FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "Dumping stack %d:", a_stack->stackID);
		FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\tFrame count: %d (Page count: %d)", a_stack->frames, a_stack->pages.size());

		const auto freezeState = a_stack->freezeState.get();
		const auto freezeName = kFreezeStateNames[freezeState == Stack::FreezeState::kUnfrozen ? 0 : freezeState == Stack::FreezeState::kFreezing ? 1 : freezeState == Stack::FreezeState::kFrozen ? 2 : 3];
		const char* stateName = GetStackStateName(a_stack->state.get()); // CALL(0x1247DB0, const char*, std::uint32_t)(static_cast<std::uint32_t>(a_stack->state.get()));  // State_GetEnumString - unseen
		FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\tState: %s (Freeze state: %s)", stateName, freezeName);

		const auto stackType = a_stack->stackType.get();
		const auto typeName = kStackTypeNames[stackType == Stack::StackType::kNormal ? 0 : stackType == Stack::StackType::kPropertyInitialize ? 1 : stackType == Stack::StackType::kInitialize ? 2 : 3];
		FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\tType: %s", typeName);

		char value[0x3F0];
		FormatVariableValueName(a_stack->returnValue, value, 0x3EB, true, false);
		FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\tReturn register: %s", value);

		FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\tHas stack callback: %s", a_stack->callback != nullptr ? "Yes" : "No");
		FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\tStack trace:");
	}

	void PrintStackTrace(RE::BSScript::Stack* a_stack, RE::BSScript::ErrorLogger* a_logger)
	{
		using Severity = RE::BSScript::ErrorLogger::Severity;

		DumpBaseStackDebugInfo(a_stack, a_logger);

		RE::BSScrapArray<RE::BSFixedString> lines;
		BuildStackTrace(a_stack, lines);

		std::uint32_t frameIndex = 0;
		for (auto* frame = a_stack->top; frame != nullptr; frame = frame->previousFrame, ++frameIndex) {
			const RE::BSTSmartPointer<RE::BSScript::IFunction> function = frame->owningFunction;

			if (frameIndex >= lines.size()) {
				FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\t\t<untranslated stack frame: %d>", static_cast<int>(frameIndex));
			} else {
				FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\t\t%s", lines[frameIndex].c_str());
			}

			const auto  instructionPointer = frame->instructionPointer;
			std::string message = std::format("\t\t\tIP: {}", static_cast<std::int32_t>(instructionPointer));

			if (function != nullptr) {
				if (!function->GetIsNative() && !function->GetIsEmpty()) {
					// only a ScriptFunction is neither: the auto-property accessors report native
					const auto* script = static_cast<const Internal::ScriptFunction*>(function.get());
					message += std::format("\tInstruction: {}", static_cast<std::int32_t>(script->instructions.GetInstructionNumberForOffset(instructionPointer)));
				}

				std::uint32_t lineNumber = 0;
				if (function->TranslateIPToLineNumber(instructionPointer, lineNumber)) {
					message += std::format("\tLine: {}", static_cast<std::int32_t>(lineNumber));
				}
			}
			a_logger->PostErrorImpl(message.c_str(), Severity::kInfo);

			const auto pageHint = a_stack->GetPageForFrame(frame);
			for (std::uint32_t i = 0; i < frame->size; ++i) {
				char value[0x3E8];
				FormatVariableValueName(frame->GetStackFrameVariable(i, pageHint), value, 0x3D8, true, false);

				RE::BSFixedString name;
				if (function == nullptr || !function->GetVarNameForStackIndex(i, name)) {
					FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\t\t\t[index %d]: %s", static_cast<int>(i), value);
				} else {
					const std::string truncatedName = std::string(name.c_str()).substr(0, 0x1D);
					FormatAndPostErrorNoStack(a_logger, Severity::kInfo, "\t\t\t[%s]: %s", truncatedName.c_str(), value);
				}
			}
		}
	}
}