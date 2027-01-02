#include "Variable.h"

#include "ReadableStringTable.h"
#include "WritableStringTable.h"
#include "engine/TLSTaskFlagGuard.h"
#include "engine/VM/OpenVM.h"

#undef GetObject  // For BSScript::Variable::GetObject

namespace Engine::Storage::BSScript
{
	void Variable::RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable) const
	{
		auto& stringTable = As<WritableStringTable>(a_stringTable);

		if (IsObject() || IsObjectArray()) {
			// Class typed: the type is the ObjectTypeInfo pointer itself, bit 0 is the array flag
			// A literal object type (`kObject` with no class) has no type info, the original would read it as a null pointer
			if (const auto* typeInfo = GetType().GetTypeInfo()) {
				stringTable.RegisterString(typeInfo->name);
			}
		} else if (IsString()) {
			// An empty string registers nothing. An uninitialized string variable holds a null string, which is not the interned empty string the table starts with
			// (entry 0), so registering it would add an entry the original does not (the original reads the string in a way that turns null into the interned
			// empty string, which is already registered). A non-null empty string is the same entry 0 and is a no-op here either way
			const auto& string = GetFixedString();
			if (!string.empty()) {
				stringTable.RegisterString(string);
			}
		}
	}

	bool Variable::Write(const SaveContext& a_context) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using RawType = RE::BSScript::TypeInfo::RawType;

		auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

		const auto type = GetType();
		const auto kind = type.GetUnmangledRawType();

		bool ok = a_context.storage->WriteValue(static_cast<std::uint8_t>(kind)) == ErrorCode::kSuccess;

		switch (kind) {
		case RawType::kObject:
			{
				// The class name. A plain `kObject` (raw value 1, no class) fails, like the original
				if (type.GetRawType() < RawType::kArraysEnd) {
					ok = false;
				} else {
					ok = ok && stringTable.WriteIndex(a_context.storage, type.GetTypeInfo()->name);
				}

				const RE::BSTSmartPointer<RE::BSScript::Object> object = GetObject();  // The reference keeps it alive across the write
				const std::uint64_t                              id = object ? a_context.saveInterface->GetObjectSaveID(object.get()) : 0;
				return ok && a_context.storage->WriteValue(id) == ErrorCode::kSuccess;
			}
		case RawType::kString:
			{
				// An empty string is the interned empty string, the same as when it was registered. An uninitialized string variable holds a null string instead
				const auto& string = GetFixedString();
				return ok && stringTable.WriteIndex(a_context.storage, string.empty() ? RE::BSFixedString("") : string);
			}
		case RawType::kObjectArray:
		case RawType::kStringArray:
		case RawType::kIntArray:
		case RawType::kFloatArray:
		case RawType::kBoolArray:
			{
				if (kind == RawType::kObjectArray) {
					// A class array carries its element class. A literal `kObjectArray` without a class fails
					if (type.GetRawType() < RawType::kArraysEnd) {
						ok = false;
					} else {
						ok = ok && stringTable.WriteIndex(a_context.storage, type.GetTypeInfo()->name);
					}
				}

				const RE::BSTSmartPointer<RE::BSScript::Array> array = GetArray();
				const std::uint64_t                             id = array ? a_context.saveInterface->GetArraySaveID(array.get()) : 0;
				return ok && a_context.storage->WriteValue(id) == ErrorCode::kSuccess;
			}
		case RawType::kInt:
			return ok && a_context.storage->WriteValue(GetSInt()) == ErrorCode::kSuccess;
		case RawType::kFloat:
			return ok && a_context.storage->WriteValue(GetFloat()) == ErrorCode::kSuccess;
		case RawType::kBool:
			return ok && a_context.storage->WriteValue(static_cast<std::uint32_t>(GetBool())) == ErrorCode::kSuccess;  // A bool takes 4 bytes
		default:  // None, and the unused NoneArray: the four value bytes, zero
			return ok && a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess;
		}
	}

	bool Variable::Read(const LoadContext& a_context, bool* a_objectOk)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using RawType = RE::BSScript::TypeInfo::RawType;
		using Severity = RE::BSScript::ErrorLogger::Severity;

		const Engine::TLSTaskFlagGuard taskGuard(Engine::TLSTaskFlagGuard::unk14);

		auto& self = static_cast<RE::BSScript::Variable&>(*this);
		auto& strings = As<ReadableStringTable>(*a_context.stringTable);

		self = RE::BSScript::Variable();  // Cleaned up first

		std::uint8_t kind = 0;
		const bool   kindRead = a_context.storage->ReadValue(kind) == ErrorCode::kSuccess;
		bool         headerOk = kindRead && (kind <= 5 || (kind >= 0xB && kind <= 0xF));
		bool         varOk = true;

		if (kind == 1 || kind == 0xB) {
			RE::BSFixedString className("");
			if (headerOk) {
				headerOk = strings.ReadString(a_context.storage, className);
			}

			RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> classType;
			if (a_context.vm->GetScriptObjectType1(className, classType) && classType) {
				auto raw = static_cast<std::size_t>(classType->GetRawType());
				if (kind == 0xB) {
					raw |= 1;  // The array bit
				}
				self = RE::BSScript::Variable(RE::BSScript::TypeInfo(static_cast<RawType>(raw)));
			} else {
				varOk = false;
				PostLoadMessageF(a_context, Severity::kError, "Variable object type %s is unknown - data will be ignored", className.c_str());
				self = RE::BSScript::Variable(RE::BSScript::TypeInfo(kind == 0xB ? RawType::kObjectArray : RawType::kObject));  // Inferred: keeps the stream in step with the writer's ID
			}
		} else if (headerOk) {
			self = RE::BSScript::Variable(RE::BSScript::TypeInfo(static_cast<RawType>(kind)));  // An invalid kind stays None here, the original keeps the bogus raw type
		}

		const RE::BSScript::TypeInfo type = GetType();
		const auto                   raw = static_cast<std::size_t>(type.GetRawType());
		const bool                   isArray = (raw >= 0xB && raw <= 0xF) || (raw >= 0x10 && (raw & 1) != 0);
		const bool                   isObject = raw == 1 || (raw >= 0x10 && (raw & 1) == 0);

		bool result = false;
		if (isArray || isObject) {
			RE::VMHandle handle = 0;
			result = headerOk && a_context.vm->ReadVMHandle(a_context.storage, handle);
			if (result && handle != 0) {
				if (isArray) {
					RE::BSTSmartPointer<RE::BSScript::Array> array;
					if (!a_context.vm->GetSavedArray(handle, array) || !array) {
						varOk = false;
						PostLoadMessageF(a_context, Severity::kError, "Array handle 0x%X is missing from the array table - variable value will be cleared", static_cast<std::uint32_t>(handle));
					} else {
						SetArray(array);
						// The original only sets the array and keeps the declared type, `SetArray` of CLIB also takes the type from the array. Arrays that natives of SKSE return have
						// elements without a type, so the variable would become a None array: scripts could not use it, and a save with it could not be loaded again
						reinterpret_cast<RE::BSScript::TypeInfo&>(self) = type;
					}
				} else {
					RE::BSTSmartPointer<RE::BSScript::Object> object;
					if (!a_context.vm->GetSavedObject(handle, object) || !object) {
						varOk = false;
						PostLoadMessageF(a_context, Severity::kError, "Object handle 0x%X is missing from the object table - variable value will be cleared", static_cast<std::uint32_t>(handle));
					} else {
						SetObject(object, type.GetRawType());  // Keeps the declared class type
					}
				}
			}
		} else if (raw == 2) {
			RE::BSFixedString text;  // No data, like the original's zeroed string
			result = headerOk && strings.ReadString(a_context.storage, text);
			if (result) {
				SetString(std::string_view(text.c_str(), text.length()));
			}
		} else {
			std::uint32_t value = 0;
			result = headerOk && a_context.storage->ReadValue(value) == ErrorCode::kSuccess;
			if (result) {
				switch (type.GetRawType()) {  // The original stores the 32 bits straight into the value
				case RawType::kInt:
					SetSInt(static_cast<std::int32_t>(value));
					break;
				case RawType::kFloat:
					SetFloat(std::bit_cast<float>(value));
					break;
				case RawType::kBool:
					SetBool((value & 0xFF) != 0);
					break;
				default:
					break;
				}
			}
		}

		if (!result || !varOk) {
			self = RE::BSScript::Variable(GetType());  // The type stays, the value is cleared
		}

		*a_objectOk = *a_objectOk && varOk;
		return result;
	}
}
