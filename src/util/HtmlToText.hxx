// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include <string>
#include <string_view>
#include <vector>

/**
 * Convert a text with simple HTML markup (as web services send
 * reviews and biographies) to plain text: elements which end a line
 * (e.g. "p" and "br") and newline characters separate paragraphs, all
 * other tags are removed, character references are resolved and
 * white space is collapsed.  Plain text passes unchanged, except for
 * its white space.
 *
 * @return the paragraphs; none of them is empty, and none contains
 * control characters
 */
std::vector<std::string>
HtmlToText(std::string_view html);
