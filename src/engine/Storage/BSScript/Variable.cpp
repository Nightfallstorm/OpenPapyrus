#include "Variable.h"

#include "WritableStringTable.h"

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
}
