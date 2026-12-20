// SPDX-License-Identifier: BSD-2-Clause

#include "util/HtmlToText.hxx"

#include <gtest/gtest.h>

using std::string_view_literals::operator""sv;

TEST(HtmlToText, Paragraphs)
{
	using Paragraphs = std::vector<std::string>;

	EXPECT_EQ(HtmlToText(""sv), Paragraphs{});
	EXPECT_EQ(HtmlToText(" \n<br />\r\n<p></p> "sv), Paragraphs{});
	EXPECT_EQ(HtmlToText("plain text"sv), Paragraphs{"plain text"});

	/* inline markup is dropped, and so is the white space around
	   a paragraph */
	EXPECT_EQ(HtmlToText("A <em>great</em>  album.\t "sv),
		  Paragraphs{"A great album."});
	EXPECT_EQ(HtmlToText("<p style=\"text-align: justify;\">One.</p><P>Two.<br />Three.</p>"sv),
		  (Paragraphs{"One.", "Two.", "Three."}));

	/* plain text with one paragraph per line */
	EXPECT_EQ(HtmlToText("One.\r\n\r\nTwo.\n<br />&copy  TiVo"sv),
		  (Paragraphs{"One.", "Two.", "\xc2\xa9 TiVo"}));

	/* character references, with and without semicolon */
	EXPECT_EQ(HtmlToText("R&amp;B &lt;live&gt; &quot;x&quot;&nbsp;&#233;&#xE9;&#x20AC;"sv),
		  Paragraphs{"R&B <live> \"x\" \xc3\xa9\xc3\xa9\xe2\x82\xac"});
	EXPECT_EQ(HtmlToText("a\xc2\xa0" "b&#10;c&#0;&#xD800;"sv),
		  Paragraphs{"a b c&#0;&#xD800;"});

	/* neither tags nor character references */
	EXPECT_EQ(HtmlToText("AT&T, Simon &copyright; 1 < 2 > 0, a <b"sv),
		  Paragraphs{"AT&T, Simon &copyright; 1 < 2 > 0, a <b"});
	EXPECT_EQ(HtmlToText("x<!-- hidden -->y</unknown>z"sv),
		  Paragraphs{"xyz"});
}
