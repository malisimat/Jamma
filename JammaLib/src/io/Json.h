///////////////////////////////////////////////////////////
//
// Author 2019 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#pragma once

#include <vector>
#include <stack>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <iostream>
#include <sstream>

namespace io
{
	class Json
	{
	public:
		struct JsonArray;
		struct JsonPart;
		struct RecoveredObjectArray;
		typedef std::variant<bool, long, unsigned long, double, std::string, JsonArray, JsonPart, std::monostate,
			RecoveredObjectArray> JsonValue;
		typedef std::variant<bool, long, unsigned long, double, std::string, std::monostate> JsonScalar;
		typedef std::variant<std::vector<bool>, std::vector<long>, std::vector<unsigned long>, std::vector<double>, std::vector<std::string>, std::vector<JsonPart>, std::vector<std::monostate>> JsonArrayType;

		struct JsonArray
		{
			unsigned int Length;
			JsonArrayType Array;
		};

		struct JsonPart
		{
			std::map<std::string, JsonValue> KeyValues;
			// Strict parsing records textual order; legacy parsing leaves this empty.
			std::vector<std::string> KeyOrder;
		};

		// A mixed array cannot satisfy the ordinary typed array readers.
		struct RecoveredObjectArray
		{
			std::vector<JsonPart> Objects;
		};
		enum class ObjectArrayRecovery { Disabled, LeadingObject };

		// Type-exact lookups borrow fields from the parsed object.
		static const JsonValue* Field(const JsonPart& json, const std::string& key)
		{
			const auto found = json.KeyValues.find(key);
			return found == json.KeyValues.end() ? nullptr : &found->second;
		}

		template<typename T>
		static const T* Get(const JsonPart& json, const std::string& key)
		{
			return std::get_if<T>(Field(json, key));
		}

		template<typename T>
		static T Value(const JsonPart& json, const std::string& key, T fallback = {})
		{
			const auto value = Get<T>(json, key);
			return value ? *value : std::move(fallback);
		}

		template<typename T>
		static const std::vector<T>* Array(const JsonValue* field)
		{
			const auto array = std::get_if<JsonArray>(field);
			return array ? std::get_if<std::vector<T>>(&array->Array) : nullptr;
		}

		template<typename T>
		static const std::vector<T>* ArrayOrEmpty(const JsonValue* field)
		{
			if (const auto values = Array<T>(field)) return values;
			// Some JSON input paths store [] as an empty bool vector.
			static const std::vector<T> empty;
			const auto flags = Array<bool>(field);
			return flags && flags->empty() ? &empty : nullptr;
		}

		static std::optional<JsonValue> FromStream(std::stringstream ss,
			ObjectArrayRecovery recovery = ObjectArrayRecovery::Disabled);
		static std::optional<JsonValue> FromStrictStream(std::stringstream ss);
		static bool ToStream(JsonValue json, std::stringstream& ss);

		static std::optional<std::string> GetString(const JsonPart& json, const std::string& key);
		static std::optional<unsigned int> GetUnsigned(const JsonPart& json, const std::string& key);

	protected:
		class Reader;
		static bool WriteValue(const JsonValue& json, std::stringstream& ss);
		static bool WriteString(const std::string& value, std::stringstream& ss);
	};
}
