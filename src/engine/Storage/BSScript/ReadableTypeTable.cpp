#include "ReadableTypeTable.h"

#include "ReadableStringTable.h"
#include "engine/BSScript/LinkerProcessor.h"
#include "engine/VM/OpenVM.h"

namespace Engine::Storage::BSScript
{
	namespace
	{
		using TypeMap = RE::BSTScrapHashMap<RE::BSFixedString, RE::BSTSmartPointer<RE::BSScript::ReadableTypeInfo>>;

		constexpr std::uint32_t kSkipped = 0xFFFFFFFF;

		TypeMap* GetOrCreateTypeMap(RE::BSScript::ReadableTypeTable& a_table)
		{
			if (a_table.typeTable != nullptr) {
				return a_table.typeTable;
			}

			// A scrap heap block: the `ScrapHeap*` that frees it, then the map
			auto* heap = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
			auto* block = static_cast<std::byte*>(heap->Allocate(sizeof(RE::ScrapHeap*) + sizeof(TypeMap), 8));
			if (block) {
				*reinterpret_cast<RE::ScrapHeap**>(block) = heap;
				a_table.typeTable = std::construct_at(reinterpret_cast<TypeMap*>(block + sizeof(RE::ScrapHeap*)));
			}
			return a_table.typeTable;
		}

		// Resolves a type name as the type table writes it ("Int", "String[]", a class name, ...) back to a type. False for a class that is not loaded or not valid
		bool ResolveSavedTypeName(const LoadContext& a_context, const RE::BSFixedString& a_typeName, RE::BSScript::TypeInfo& a_out)
		{
			using RawType = RE::BSScript::TypeInfo::RawType;

			struct BuiltIn
			{
				RE::BSFixedString name;
				RawType           type;
			};
			static const std::array<BuiltIn, 9> builtIns{ {
				{ RE::BSFixedString("None"), RawType::kNone },
				{ RE::BSFixedString("String"), RawType::kString },
				{ RE::BSFixedString("String[]"), RawType::kStringArray },
				{ RE::BSFixedString("Int"), RawType::kInt },
				{ RE::BSFixedString("Int[]"), RawType::kIntArray },
				{ RE::BSFixedString("Float"), RawType::kFloat },
				{ RE::BSFixedString("Float[]"), RawType::kFloatArray },
				{ RE::BSFixedString("Bool"), RawType::kBool },
				{ RE::BSFixedString("Bool[]"), RawType::kBoolArray },
			} };

			for (const auto& builtIn : builtIns) {
				if (a_typeName == builtIn.name) {
					a_out = RE::BSScript::TypeInfo(builtIn.type);
					return true;
				}
			}

			RE::BSFixedString baseName = a_typeName;
			bool              isArray = false;
			const std::string_view text(a_typeName.c_str(), a_typeName.length());
			if (text.ends_with("[]")) {
				isArray = true;
				baseName = RE::BSFixedString(std::string(text.substr(0, text.size() - 2)).c_str());
			}

			RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
			if (!a_context.vm->GetScriptObjectType1(baseName, typeInfo) || !typeInfo || typeInfo->linkedValid != RE::BSScript::ObjectTypeInfo::LinkValidState::kLinkedValid) {
				a_out = RE::BSScript::TypeInfo();
				return false;
			}

			auto raw = static_cast<std::uintptr_t>(typeInfo->GetRawType());
			if (isArray) {
				raw |= 1;
			}
			a_out = RE::BSScript::TypeInfo(static_cast<RawType>(raw));
			return true;
		}
	}

	bool ReadableTypeTable::Read(const LoadContext& a_context)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using Severity = RE::BSScript::ErrorLogger::Severity;

		auto& strings = As<ReadableStringTable>(*a_context.stringTable);

		const auto warn = [&](const char* a_format, const RE::BSFixedString& a_first, const RE::BSFixedString& a_second = {}, const RE::BSFixedString& a_third = {}) {
			PostLoadMessageF(a_context, Severity::kWarning, a_format, a_first.c_str(), a_second.c_str(), a_third.c_str());
		};

		std::uint32_t typeCount = 0;
		bool          ok = a_context.storage->ReadValue(typeCount) == ErrorCode::kSuccess;

		// Every type has its name in the string table. More types than strings means that the string table ended in the wrong place, see its `Init`
		if (typeCount > strings.entries->size()) {
			return false;
		}

		auto* table = GetOrCreateTypeMap(*this);
		table->reserve(typeCount);  // Also when the count could not be read

		for (std::uint32_t typeIndex = 0; ok && typeIndex < typeCount; ++typeIndex) {
			RE::BSFixedString scriptName("");
			RE::BSFixedString parentName("");
			std::uint32_t     variableCount = 0;

			// The header: script name, parent name, variable count. A failure only clears `ok`, everything below still runs for this type
			ok = strings.ReadString(a_context.storage, scriptName) &&
			     strings.ReadString(a_context.storage, parentName) &&
			     a_context.storage->ReadValue(variableCount) == ErrorCode::kSuccess;

			RE::BSScrapArray<std::uint32_t> variableMap;
			variableMap.reserve(variableCount);

			RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
			const bool                                        found = a_context.vm->GetScriptObjectType1(scriptName, typeInfo);
			const bool                                        valid = found && typeInfo && typeInfo->linkedValid == RE::BSScript::ObjectTypeInfo::LinkValidState::kLinkedValid;

			std::unordered_map<RE::BSFixedString, std::uint32_t> variableIndices;  // The actual variable name -> its index
			if (valid) {
				Engine::BSScript::LinkerProcessor::PopulateVariableSlotMap(typeInfo, variableIndices, false);
			} else {
				warn("Unable to get type %s referenced by the save game. Objects of this type will not be loaded.", scriptName);
			}

			// The variable records are read for an unusable type as well, so the stream stays in step
			for (std::uint32_t variable = 0; ok; ++variable) {
				if (variable >= variableCount) {
					if (valid) {  // The whole type was read: it is kept
						RE::BSTSmartPointer<RE::BSScript::ReadableTypeInfo> node(RE::BSScript::ReadableTypeInfo::Create());
						if (node) {
							node->parentName = parentName;
							std::swap(node->variableMap, variableMap);
							table->emplace(scriptName, node);  // The original inserts, growing the table until it fits. A name that is already there keeps its first entry
						}
					}
					break;
				}

				RE::BSFixedString variableName("");
				RE::BSFixedString variableTypeName("");
				ok = strings.ReadString(a_context.storage, variableName) &&
				     strings.ReadString(a_context.storage, variableTypeName);

				if (valid) {  // Also after a failed read, as in the original
					std::uint32_t mapped = kSkipped;

					const auto it = variableIndices.find(variableName);
					if (it == variableIndices.end()) {
						warn("Variable %s on script %s loaded from save not found within the actual object. This variable will be skipped.", variableName, scriptName);
					} else {
						RE::BSScript::TypeInfo savedType;
						if (!ResolveSavedTypeName(a_context, variableTypeName, savedType)) {
							warn("Variable %s on script %s has an invalid type %s loaded from save. This variable will be skipped.", variableName, scriptName, variableTypeName);
						} else {
							const RE::BSScript::TypeInfo actualType = typeInfo->GetOwnVariableType(variableName, true);
							if (savedType != actualType) {
								warn("Type of variable %s on script %s, which is %s, doesn't match the type loaded in the actual object. This variable will be skipped.", variableName, scriptName, variableTypeName);
							} else {
								mapped = it->second;
							}
						}
					}

					variableMap.push_back(mapped);
				}
			}
		}

		return ok;
	}

	void ReadableTypeTable::Destroy()
	{
		if (auto* map = std::exchange(typeTable, nullptr)) {
			DestroyScrapHashMap(map);  // Releases every entry, which frees the entries' own blocks
		}
	}

	bool ReadableTypeTable::GetVariableMap(const RE::BSFixedString& a_typeName, RE::BSScrapArray<std::uint32_t>& a_out) const
	{
		if (typeTable == nullptr) {
			return false;
		}

		const auto find = [this](const RE::BSFixedString& a_name) -> RE::BSTSmartPointer<RE::BSScript::ReadableTypeInfo> {
			const auto it = typeTable->find(a_name);
			return it != typeTable->end() ? it->second : nullptr;
		};

		RE::BSTSmartPointer<RE::BSScript::ReadableTypeInfo> node = find(a_typeName);
		if (!node) {
			return false;
		}

		// Walks up the saved parents, counting the saved variables of every type on the way
		std::uint32_t total = 0;
		for (std::size_t hops = 0;; ++hops) {
			total += node->variableMap.size();
			if (node->parentName.empty()) {
				break;
			}

			node = find(node->parentName);
			if (!node || hops > typeTable->size()) {  // The hop limit stops a loop of parents, which would never end in the original
				return false;
			}
		}

		a_out.clear();
		if (total == 0) {
			a_out.shrink_to_fit();
			return true;
		}

		a_out.reserve(total);
		return AppendVariableMaps(a_typeName, a_out, 0);
	}

	bool ReadableTypeTable::AppendVariableMaps(const RE::BSFixedString& a_typeName, RE::BSScrapArray<std::uint32_t>& a_out, std::size_t a_depth) const
	{
		if (typeTable == nullptr) {
			return false;
		}

		const auto it = typeTable->find(a_typeName);
		if (it == typeTable->end() || !it->second) {
			return false;
		}

		const RE::BSTSmartPointer<RE::BSScript::ReadableTypeInfo> node = it->second;
		if (!node->parentName.empty()) {
			if (a_depth > typeTable->size() || !AppendVariableMaps(node->parentName, a_out, a_depth + 1)) {
				return false;
			}
		}

		a_out.reserve(a_out.size() + node->variableMap.size());
		for (const std::uint32_t index : node->variableMap) {
			a_out.push_back(index);
		}
		return true;
	}
}
