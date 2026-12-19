///////////////////////////////////////////////////////////
//
// Author 2019 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "Json.h"

#include <exception>
#include <cmath>
#include <algorithm>
#include <locale>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

using namespace io;

class Json::Reader
{
public:
	Reader(std::stringstream& stream, bool legacy, ObjectArrayRecovery recovery = ObjectArrayRecovery::Disabled)
		: Stream(stream), Legacy(legacy), Recovery(recovery) {}

	std::optional<JsonValue> Read()
	{
		auto value = ReadValue(0u);
		SkipSpace();
		if (!value || Stream.peek() != std::char_traits<char>::eof())
			return std::nullopt;
		return value;
	}

private:
	std::stringstream& Stream;
	const bool Legacy;
	const ObjectArrayRecovery Recovery;
	static constexpr unsigned int MaxDepth = 64u;

	void SkipSpace()
	{
		for (;;)
		{
			const auto ch = Stream.peek();
			if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' &&
				!(Legacy && (ch == '\f' || ch == '\v')))
				return;
			Stream.get();
		}
	}

	bool Consume(char expected)
	{
		if (Stream.peek() != expected)
			return false;
		Stream.get();
		return true;
	}

	bool ReadHex(unsigned int& value)
	{
		value = 0u;
		for (unsigned int i = 0u; i < 4u; ++i)
		{
			const auto ch = Stream.get();
			unsigned int digit;
			if (ch >= '0' && ch <= '9') digit = ch - '0';
			else if (ch >= 'a' && ch <= 'f') digit = ch - 'a' + 10u;
			else if (ch >= 'A' && ch <= 'F') digit = ch - 'A' + 10u;
			else return false;
			value = (value << 4u) | digit;
		}
		return true;
	}

	static void AppendUtf8(std::string& text, unsigned int point)
	{
		if (point <= 0x7fu) text.push_back(static_cast<char>(point));
		else if (point <= 0x7ffu)
		{
			text.push_back(static_cast<char>(0xc0u | (point >> 6u)));
			text.push_back(static_cast<char>(0x80u | (point & 0x3fu)));
		}
		else if (point <= 0xffffu)
		{
			text.push_back(static_cast<char>(0xe0u | (point >> 12u)));
			text.push_back(static_cast<char>(0x80u | ((point >> 6u) & 0x3fu)));
			text.push_back(static_cast<char>(0x80u | (point & 0x3fu)));
		}
		else
		{
			text.push_back(static_cast<char>(0xf0u | (point >> 18u)));
			text.push_back(static_cast<char>(0x80u | ((point >> 12u) & 0x3fu)));
			text.push_back(static_cast<char>(0x80u | ((point >> 6u) & 0x3fu)));
			text.push_back(static_cast<char>(0x80u | (point & 0x3fu)));
		}
	}

	std::optional<std::string> ReadString()
	{
		if (!Consume('"')) return std::nullopt;
		std::string text;
		for (;;)
		{
			const auto ch = Stream.get();
			if (ch == std::char_traits<char>::eof() || (!Legacy && ch < 0x20))
				return std::nullopt;
			if (ch == '"') return text;
			if (ch != '\\')
			{
				if (Legacy || ch < 0x80)
					text.push_back(static_cast<char>(ch));
				else
				{
					unsigned int count;
					unsigned int point;
					unsigned int minimum;
					if (ch >= 0xc2 && ch <= 0xdf) { count = 1u; point = ch & 0x1f; minimum = 0x80u; }
					else if (ch >= 0xe0 && ch <= 0xef) { count = 2u; point = ch & 0x0f; minimum = 0x800u; }
					else if (ch >= 0xf0 && ch <= 0xf4) { count = 3u; point = ch & 0x07; minimum = 0x10000u; }
					else return std::nullopt;
					for (unsigned int i = 0u; i < count; ++i)
					{
						const auto next = Stream.get();
						if (next < 0x80 || next > 0xbf) return std::nullopt;
						point = (point << 6u) | (next & 0x3f);
					}
					if (point < minimum || point > 0x10ffffu ||
						(point >= 0xd800u && point <= 0xdfffu))
						return std::nullopt;
					AppendUtf8(text, point);
				}
				continue;
			}
			const auto escape = Stream.get();
			if (escape == std::char_traits<char>::eof()) return std::nullopt;
			switch (escape)
			{
			case '"': text.push_back('"'); break;
			case '\\': text.push_back('\\'); break;
			case '/': text.push_back('/'); break;
			case 'b': text.push_back('\b'); break;
			case 'f': text.push_back('\f'); break;
			case 'n': text.push_back('\n'); break;
			case 'r': text.push_back('\r'); break;
			case 't': text.push_back('\t'); break;
			case 'u':
			{
				unsigned int point;
				if (!ReadHex(point)) return std::nullopt;
				// The legacy reader interpreted only ASCII Unicode escapes.
				if (Legacy)
				{
					if (point <= 0x7fu) text.push_back(static_cast<char>(point));
					break;
				}
				if (point >= 0xd800u && point <= 0xdbffu)
				{
					unsigned int low;
					if (!Consume('\\') || !Consume('u') || !ReadHex(low) ||
						low < 0xdc00u || low > 0xdfffu)
						return std::nullopt;
					point = 0x10000u + ((point - 0xd800u) << 10u) + low - 0xdc00u;
				}
				else if (point >= 0xdc00u && point <= 0xdfffu)
					return std::nullopt;
				AppendUtf8(text, point);
				break;
			}
			default:
				if (!Legacy) return std::nullopt;
				text.push_back(static_cast<char>(escape));
				break;
			}
		}
	}

	std::optional<JsonValue> ReadNumber()
	{
		std::string token;
		if (Consume('-')) token.push_back('-');
		if (Consume('0')) token.push_back('0');
		else
		{
			if (Stream.peek() < '1' || Stream.peek() > '9') return std::nullopt;
			do { token.push_back(static_cast<char>(Stream.get())); }
			while (Stream.peek() >= '0' && Stream.peek() <= '9');
		}
		bool floating = false;
		if (Consume('.'))
		{
			floating = true;
			token.push_back('.');
			if (Stream.peek() < '0' || Stream.peek() > '9') return std::nullopt;
			do { token.push_back(static_cast<char>(Stream.get())); }
			while (Stream.peek() >= '0' && Stream.peek() <= '9');
		}
		if (Stream.peek() == 'e' || Stream.peek() == 'E')
		{
			floating = true;
			token.push_back(static_cast<char>(Stream.get()));
			if (Stream.peek() == '+' || Stream.peek() == '-')
				token.push_back(static_cast<char>(Stream.get()));
			if (Stream.peek() < '0' || Stream.peek() > '9') return std::nullopt;
			do { token.push_back(static_cast<char>(Stream.get())); }
			while (Stream.peek() >= '0' && Stream.peek() <= '9');
		}
		try
		{
			if (!floating)
			{
				if (token.front() == '-')
				{
					const auto value = std::stoll(token);
					if (value >= (std::numeric_limits<long>::min)() &&
						value <= (std::numeric_limits<long>::max)())
						return static_cast<long>(value);
				}
				else
				{
					const auto value = std::stoull(token);
					if (value <= (std::numeric_limits<unsigned long>::max)())
						return static_cast<unsigned long>(value);
				}
			}
		}
		catch (const std::exception&) {}
		std::stringstream number(token);
		number.imbue(std::locale::classic());
		double value;
		if (!(number >> value) || !std::isfinite(value)) return std::nullopt;
		return value;
	}

	template<typename To, typename From, typename Number>
	static std::vector<To> PromoteNumbers(const std::vector<From>& values, Number number)
	{
		std::vector<To> promoted;
		promoted.reserve(values.size() + 1u);
		for (auto value : values)
			promoted.push_back(static_cast<To>(value));
		promoted.push_back(static_cast<To>(number));
		return promoted;
	}

	template<typename Number>
	static bool AppendLegacyNumber(JsonArrayType& array, Number number)
	{
		if (auto decimal = std::get_if<std::vector<double>>(&array))
		{
			decimal->push_back(static_cast<double>(number));
			return true;
		}

		constexpr auto maxSigned = static_cast<unsigned long>((std::numeric_limits<long>::max)());
		if (auto signedValues = std::get_if<std::vector<long>>(&array))
		{
			if constexpr (std::is_same_v<Number, unsigned long>)
			{
				if (number <= maxSigned)
				{
					signedValues->push_back(static_cast<long>(number));
					return true;
				}
			}
			array = PromoteNumbers<double>(*signedValues, number);
			return true;
		}

		if (auto unsignedValues = std::get_if<std::vector<unsigned long>>(&array))
		{
			if constexpr (std::is_same_v<Number, long>)
			{
				if (std::all_of(unsignedValues->begin(), unsignedValues->end(),
					[](unsigned long value) { return value <= maxSigned; }))
				{
					array = PromoteNumbers<long>(*unsignedValues, number);
					return true;
				}
			}
			array = PromoteNumbers<double>(*unsignedValues, number);
			return true;
		}
		return false;
	}

	bool AppendArray(JsonArray& array, JsonValue&& value)
	{
		if (array.Length == (std::numeric_limits<unsigned int>::max)())
			return false;

		const auto appended = std::visit([this, &array](auto&& item) -> bool
		{
			using ValueType = std::decay_t<decltype(item)>;
			if constexpr (std::is_same_v<ValueType, JsonArray> || std::is_same_v<ValueType, RecoveredObjectArray>)
				return false;
			else
			{
				// A null marker can also represent an unsupported nested legacy array.
				if constexpr (std::is_same_v<ValueType, std::monostate>)
				{
					if (Legacy) return false;
				}
				using VectorType = std::vector<ValueType>;
				if (array.Length == 0u) array.Array = VectorType{};
				if (auto values = std::get_if<VectorType>(&array.Array))
				{
					values->push_back(std::move(item));
					return true;
				}
				// Defaults coordinates need integers. JAM mixes can also contain fractional values.
				if constexpr (std::is_same_v<ValueType, long> ||
					std::is_same_v<ValueType, unsigned long> || std::is_same_v<ValueType, double>)
					return Legacy && AppendLegacyNumber(array.Array, item);
				return false;
			}
		}, std::move(value));

		if (appended) ++array.Length;
		return appended;
	}

	int LiteralCharacter(int ch) const
	{
		return Legacy && ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch;
	}

	bool ConsumeLiteral(std::string_view literal)
	{
		for (const auto ch : literal)
			if (LiteralCharacter(Stream.get()) != ch)
				return false;
		return true;
	}

	std::optional<JsonValue> ReadValue(unsigned int depth)
	{
		if (depth > MaxDepth) return std::nullopt;
		SkipSpace();
		if (Stream.peek() == '"')
		{
			auto value = ReadString();
			if (!value) return std::nullopt;
			return std::move(*value);
		}
		if (Consume('{'))
		{
			JsonPart object;
			SkipSpace();
			if (Consume('}')) return object;
			for (;;)
			{
				SkipSpace();
				auto key = ReadString();
				SkipSpace();
				if (!key || !Consume(':')) return std::nullopt;
				auto value = ReadValue(depth + 1u);
				if (!value) return std::nullopt;
				if (Legacy)
					object.KeyValues.insert_or_assign(std::move(*key), std::move(*value));
				else
				{
					if (!object.KeyValues.emplace(*key, std::move(*value)).second)
						return std::nullopt;
					object.KeyOrder.push_back(std::move(*key));
				}
				SkipSpace();
				if (Consume('}')) return object;
				if (!Consume(',')) return std::nullopt;
			}
		}
		if (Consume('['))
		{
			std::optional<JsonArray> array{JsonArray{0u, std::vector<bool>{}}};
			bool recovered = false;
			SkipSpace();
			if (Consume(']')) return std::move(*array);
			for (;;)
			{
				auto value = ReadValue(depth + 1u);
				if (!value) return std::nullopt;
				if (array && !AppendArray(*array, std::move(*value)))
				{
					if (!Legacy) return std::nullopt;
					// Keep object rows only when the array began with one. Every value
					// still goes through the same syntax and depth checks.
					if (Recovery == ObjectArrayRecovery::LeadingObject
						&& std::holds_alternative<std::vector<JsonPart>>(array->Array)
						&& !std::holds_alternative<JsonPart>(*value))
						recovered = true;
					else
						array.reset();
				}
				SkipSpace();
				if (Consume(']'))
				{
					if (!array) return std::monostate{};
					if (recovered) return RecoveredObjectArray{
						std::get<std::vector<JsonPart>>(std::move(array->Array))};
					return std::move(*array);
				}
				if (!Consume(',')) return std::nullopt;
			}
		}
		if (Stream.peek() == '-' || (Stream.peek() >= '0' && Stream.peek() <= '9'))
			return ReadNumber();
		switch (LiteralCharacter(Stream.peek()))
		{
		case 't':
			if (ConsumeLiteral("true")) return true;
			break;
		case 'f':
			if (ConsumeLiteral("false")) return false;
			break;
		case 'n':
			if (ConsumeLiteral("null")) return std::monostate{};
			break;
		}
		return std::nullopt;
	}
};

std::optional<Json::JsonValue> Json::FromStrictStream(std::stringstream ss)
{
	return Reader(ss, false).Read();
}

std::optional<Json::JsonValue> Json::FromStream(std::stringstream ss, ObjectArrayRecovery recovery)
{
	return Reader(ss, true, recovery).Read();
}

bool Json::ToStream(Json::JsonValue json, std::stringstream& ss)
{
	return WriteValue(json, ss);
}

bool Json::WriteString(const std::string& value, std::stringstream& ss)
{
	ss << '"';
	for (const unsigned char ch : value)
	{
		switch (ch)
		{
		case '\\': ss << "\\\\"; break;
		case '"': ss << "\\\""; break;
		case '\b': ss << "\\b"; break;
		case '\f': ss << "\\f"; break;
		case '\n': ss << "\\n"; break;
		case '\r': ss << "\\r"; break;
		case '\t': ss << "\\t"; break;
		default:
			if (ch < 0x20u)
			{
				static constexpr char hexDigits[] = "0123456789ABCDEF";
				ss << "\\u00" << hexDigits[ch >> 4] << hexDigits[ch & 0x0Fu];
			}
			else
			{
				ss << static_cast<char>(ch);
			}
			break;
		}
	}
	ss << '"';
	return true;
}

bool Json::WriteValue(const JsonValue& json, std::stringstream& ss)
{
	return std::visit([&ss](const auto& value) -> bool
		{
			using ValueType = std::decay_t<decltype(value)>;
			if constexpr (std::is_same_v<ValueType, std::monostate> || std::is_same_v<ValueType, RecoveredObjectArray>)
			{
				ss << "null";
				return true;
			}
			else if constexpr (std::is_same_v<ValueType, bool>)
			{
				ss << (value ? "true" : "false");
				return true;
			}
			else if constexpr (std::is_same_v<ValueType, long> || std::is_same_v<ValueType, unsigned long>)
			{
				ss << value;
				return true;
			}
			else if constexpr (std::is_same_v<ValueType, double>)
			{
				ss << value;
				return true;
			}
			else if constexpr (std::is_same_v<ValueType, std::string>)
			{
				return WriteString(value, ss);
			}
			else if constexpr (std::is_same_v<ValueType, JsonArray>)
			{
				ss << '[';
				std::visit([&ss](const auto& arrayValues)
					{
						for (std::size_t i = 0; i < arrayValues.size(); ++i)
						{
							if (i > 0u)
								ss << ',';
							Json::WriteValue(arrayValues[i], ss);
						}
					}, value.Array);
				ss << ']';
				return true;
			}
			else if constexpr (std::is_same_v<ValueType, JsonPart>)
			{
				ss << '{';
				bool first = true;
				auto writeMember = [&](const auto& keyValue)
				{
					if (!first) ss << ',';
					first = false;
					WriteString(keyValue.first, ss);
					ss << ':';
					WriteValue(keyValue.second, ss);
				};
				for (const auto& key : value.KeyOrder)
				{
					const auto member = value.KeyValues.find(key);
					if (member != value.KeyValues.end()) writeMember(*member);
				}
				for (const auto& keyValue : value.KeyValues)
					if (std::find(value.KeyOrder.begin(), value.KeyOrder.end(), keyValue.first) == value.KeyOrder.end())
						writeMember(keyValue);
				ss << '}';
				return true;
			}
			else
			{
				return false;
			}
		}, json);
}

std::optional<std::string> Json::GetString(const JsonPart& json, const std::string& key)
{
	if (const auto value = Get<std::string>(json, key))
		return *value;

	return std::nullopt;
}

std::optional<unsigned int> Json::GetUnsigned(const JsonPart& json, const std::string& key)
{
	if (const auto value = Get<unsigned long>(json, key))
		return static_cast<unsigned int>(*value);

	return std::nullopt;
}
