// SPDX-License-Identifier: BSD-2-Clause

#include "HtmlToText.hxx"
#include "CharUtil.hxx"
#include "UTF8.hxx"

#include <algorithm>
#include <array>

using std::string_view_literals::operator""sv;

[[gnu::const]]
static bool
IsControlChar(char ch) noexcept
{
	return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f;
}

struct HtmlEntity {
	std::string_view name, value;
};

/**
 * The entities which are known.  In the texts of some web services,
 * they lack the semicolon.
 */
static constexpr std::array html_entities{
	HtmlEntity{"amp"sv, "&"sv},
	HtmlEntity{"apos"sv, "'"sv},
	HtmlEntity{"copy"sv, "\xc2\xa9"sv},
	HtmlEntity{"gt"sv, ">"sv},
	HtmlEntity{"lt"sv, "<"sv},
	HtmlEntity{"nbsp"sv, " "sv},
	HtmlEntity{"quot"sv, "\""sv},
	HtmlEntity{"reg"sv, "\xc2\xae"sv},
};

/**
 * The elements which end a paragraph.
 */
static constexpr std::array html_blocks{
	"blockquote"sv, "br"sv, "div"sv,
	"h1"sv, "h2"sv, "h3"sv, "h4"sv, "h5"sv, "h6"sv,
	"li"sv, "ol"sv, "p"sv, "tr"sv, "ul"sv,
};

/**
 * Parse the character reference at the beginning of the string
 * (after the ampersand).
 *
 * @param length the number of characters which were consumed
 * @return the text it stands for or an empty string if this is not a
 * known character reference
 */
static std::string
ParseHtmlEntity(std::string_view s, std::size_t &length)
{
	std::size_t n = 0;
	std::string result;

	if (s.starts_with('#')) {
		const bool hex = s.size() > 1 && (s[1] == 'x' || s[1] == 'X');
		n = hex ? 2 : 1;

		unsigned value = 0;
		std::size_t n_digits = 0;
		for (; n < s.size() && n_digits < 7; ++n, ++n_digits) {
			const char ch = s[n];
			if (IsDigitASCII(ch))
				value = value * (hex ? 16 : 10) + (ch - '0');
			else if (hex && IsHexDigit(ch))
				value = value * 16 + 10 + ((ch | 0x20) - 'a');
			else
				break;
		}

		if (n_digits == 0 || value == 0 || value > 0x10ffff ||
		    (value >= 0xd800 && value < 0xe000))
			return {};

		if (value < 0x20 || value == 0x7f || value == 0xa0)
			result = " ";
		else {
			char buffer[8];
			const char *const end = UnicodeToUTF8(value, buffer);
			result.assign(buffer, end - buffer);
		}
	} else {
		while (n < s.size() && n < 12 && IsAlphaNumericASCII(s[n]))
			++n;

		const auto name = s.substr(0, n);
		const auto i = std::find_if(html_entities.begin(),
					    html_entities.end(),
					    [name](const auto &e){
						    return e.name == name;
					    });
		if (i == html_entities.end())
			return {};

		result = i->value;
	}

	if (n < s.size() && s[n] == ';')
		++n;

	length = n;
	return result;
}

/**
 * Parse the tag at the beginning of the string (after the "less
 * than" sign).
 *
 * @param length the number of characters which were consumed
 * @param block does this tag end a paragraph?
 * @return false if this is not a tag
 */
static bool
ParseHtmlTag(std::string_view s, std::size_t &length, bool &block) noexcept
{
	std::size_t i = 0;
	if (s.starts_with('/'))
		++i;
	else if (s.starts_with('!')) {
		/* a comment or a declaration */
		const auto end = s.find('>');
		if (end == s.npos)
			return false;

		length = end + 1;
		block = false;
		return true;
	}

	const std::size_t name_start = i;
	while (i < s.size() && IsAlphaNumericASCII(s[i]))
		++i;

	if (i == name_start || !IsAlphaASCII(s[name_start]))
		return false;

	const auto end = s.find('>', i);
	if (end == s.npos)
		return false;

	std::string name{s.substr(name_start, i - name_start)};
	std::transform(name.begin(), name.end(), name.begin(), ToLowerASCII);

	length = end + 1;
	block = std::find(html_blocks.begin(), html_blocks.end(),
			  std::string_view{name}) != html_blocks.end();
	return true;
}

std::vector<std::string>
HtmlToText(std::string_view html)
{
	std::vector<std::string> result;
	std::string paragraph;

	const auto end_paragraph = [&result, &paragraph]{
		while (paragraph.ends_with(' '))
			paragraph.pop_back();

		if (!paragraph.empty())
			result.emplace_back(std::move(paragraph));

		paragraph.clear();
	};

	const auto add = [&paragraph](std::string_view s){
		for (const char ch : s) {
			if (ch != ' ')
				paragraph.push_back(ch);
			else if (!paragraph.empty() && paragraph.back() != ' ')
				/* no space at the beginning and no
				   more than one between words */
				paragraph.push_back(ch);
		}
	};

	while (!html.empty()) {
		const char ch = html.front();
		html.remove_prefix(1);

		std::size_t length;

		if (ch == '\n') {
			/* some of the texts are not HTML, but plain
			   text with one paragraph per line */
			end_paragraph();
		} else if (IsControlChar(ch)) {
			add(" "sv);
		} else if (bool block; ch == '<' &&
			   ParseHtmlTag(html, length, block)) {
			html.remove_prefix(length);
			if (block)
				end_paragraph();
		} else if (ch == '&') {
			const auto value = ParseHtmlEntity(html, length);
			if (value.empty())
				paragraph.push_back(ch);
			else {
				html.remove_prefix(length);
				add(value);
			}
		} else if (ch == '\xc2' && html.starts_with('\xa0')) {
			/* a non-breaking space */
			html.remove_prefix(1);
			add(" "sv);
		} else {
			const char s[]{ch};
			add(std::string_view{s, 1});
		}
	}

	end_paragraph();
	return result;
}
