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
		typedef std::variant<bool, long, unsigned long, double, std::string, JsonArray, JsonPart, std::monostate> JsonValue;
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

		static std::optional<JsonValue> FromStream(std::stringstream ss);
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
