// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "web_fetch.h"

#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/dom/interfaces/element.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/dom/interfaces/text.h>
#include <lexbor/html/interfaces/document.h>
#include <poppler/cpp/poppler-document.h>
#include <poppler/cpp/poppler-page.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "http.h"
#include "json.h"

namespace microcodex {
namespace {

constexpr std::size_t maximum_fetch_bytes = 4 * 1024 * 1024;
constexpr std::size_t default_maximum_characters = 20000;
constexpr std::size_t maximum_output_characters = 60000;
constexpr std::string_view browser_user_agent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36";
constexpr char explicit_line_break = '\x01';

struct HtmlDocumentDeleter {
    void operator()(lxb_html_document_t* document) const {
        if (document != nullptr) lxb_html_document_destroy(document);
    }
};
using HtmlDocumentPtr = std::unique_ptr<lxb_html_document_t, HtmlDocumentDeleter>;

std::string_view bytesView(const lxb_char_t* data, const std::size_t length) {
    if (data == nullptr) return {};
    return {reinterpret_cast<const char*>(data), length};
}

lxb_dom_element_t* asElement(lxb_dom_node_t* node) {
    return node != nullptr && node->type == LXB_DOM_NODE_TYPE_ELEMENT ? lxb_dom_interface_element(node) : nullptr;
}

std::string elementName(lxb_dom_node_t* node) {
    lxb_dom_element_t* element = asElement(node);
    if (element == nullptr) return {};
    std::size_t length = 0;
    const lxb_char_t* name = lxb_dom_element_local_name(element, &length);
    std::string result(bytesView(name, length));
    std::ranges::transform(result, result.begin(), [](const unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return result;
}

std::string attribute(lxb_dom_node_t* node, const std::string_view name) {
    lxb_dom_element_t* element = asElement(node);
    if (element == nullptr) return {};
    auto* attr = lxb_dom_element_attr_is_exist(element, reinterpret_cast<const lxb_char_t*>(name.data()), name.size());
    if (attr == nullptr) return {};
    std::size_t length = 0;
    const lxb_char_t* value = lxb_dom_attr_value(attr, &length);
    return std::string(bytesView(value, length));
}

std::string lower(std::string_view value) {
    std::string result(value);
    std::ranges::transform(result, result.begin(), [](const unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return result;
}

std::size_t unicodeWhitespaceLength(const std::string_view input, const std::size_t position) {
    const auto byte = [&input](const std::size_t index) {
        return index < input.size() ? static_cast<unsigned char>(input[index]) : 0;
    };
    if (byte(position) == 0xc2 && byte(position + 1) == 0xa0) return 2;
    if (byte(position) == 0xe1 && byte(position + 1) == 0x9a && byte(position + 2) == 0x80) return 3;
    if (byte(position) == 0xe2 && byte(position + 1) == 0x80 &&
        ((byte(position + 2) >= 0x80 && byte(position + 2) <= 0x8b) || byte(position + 2) == 0xaf)) {
        return 3;
    }
    if (byte(position) == 0xe3 && byte(position + 1) == 0x80 && byte(position + 2) == 0x80) return 3;
    return 0;
}

std::string normalizedWhitespace(const std::string_view input) {
    std::string output;
    output.reserve(input.size());
    bool pending_space = false;
    for (std::size_t position = 0; position < input.size(); ++position) {
        const char raw_character = input[position];
        const auto character = static_cast<unsigned char>(raw_character);
        if (raw_character == explicit_line_break) {
            while (!output.empty() && output.back() == ' ') output.pop_back();
            if (!output.empty() && output.back() != '\n') output.push_back('\n');
            pending_space = false;
            continue;
        }
        const std::size_t unicode_space_length = unicodeWhitespaceLength(input, position);
        if (std::isspace(character) != 0 || unicode_space_length != 0) {
            pending_space = !output.empty() && output.back() != '\n';
            if (unicode_space_length != 0) position += unicode_space_length - 1;
            continue;
        }
        if (pending_space) {
            output.push_back(' ');
            pending_space = false;
        }
        output.push_back(static_cast<char>(character));
    }
    return output;
}

std::string nodeText(lxb_dom_node_t* node) {
    if (node == nullptr) return {};
    std::size_t length = 0;
    const lxb_char_t* text = lxb_dom_node_text_content(node, &length);
    return std::string(bytesView(text, length));
}

bool containsWordish(const std::string& haystack, const std::string_view needle) {
    return haystack.find(needle) != std::string::npos;
}

std::string identityMarkers(lxb_dom_node_t* node) {
    std::string markers = lower(attribute(node, "class"));
    markers.push_back(' ');
    markers += lower(attribute(node, "id"));
    markers.push_back(' ');
    markers += lower(attribute(node, "role"));
    return markers;
}

bool negativeMarker(lxb_dom_node_t* node) {
    static constexpr std::array markers{
        "advert",   "banner",  "breadcrumb", "cookie", "comment", "footer",   "header",  "menu",
        "modal",    "nav",     "newsletter", "popup",   "promo",   "citation", "footnote",
        "bibliography", "related", "share",   "sidebar", "social",   "sponsor", "subscribe",  "toolbar",
        "ambox",    "catlinks", "hatnote",  "metadata", "navbox",   "noprint", "print",
    };
    const std::string markers_text = identityMarkers(node);
    const std::string tag = elementName(node);
    if ((tag == "ol" || tag == "ul" || tag == "section" || tag == "div") &&
        containsWordish(markers_text, "references")) {
        return true;
    }
    return std::ranges::any_of(markers, [&markers_text](const std::string_view marker) {
        return containsWordish(markers_text, marker);
    });
}

bool positiveMarker(lxb_dom_node_t* node) {
    static constexpr std::array markers{"article", "content", "docs",     "entry",   "main",
                                        "markdown", "page",    "post",    "prose",   "readme",
                                        "story",    "text",    "wiki",    "body",    "author",  "description"};
    const std::string markers_text = identityMarkers(node);
    return std::ranges::any_of(markers, [&markers_text](const std::string_view marker) {
        return containsWordish(markers_text, marker);
    });
}

bool hiddenElement(lxb_dom_node_t* node) {
    if (!attribute(node, "hidden").empty() || lower(attribute(node, "aria-hidden")) == "true") return true;
    const std::string style = lower(attribute(node, "style"));
    return style.find("display:none") != std::string::npos || style.find("display: none") != std::string::npos ||
           style.find("visibility:hidden") != std::string::npos || style.find("visibility: hidden") != std::string::npos;
}

bool citationSup(lxb_dom_node_t* node) {
    const std::string markers = identityMarkers(node);
    if (containsWordish(markers, "reference") || containsWordish(markers, "citation") || containsWordish(markers, "footnote")) {
        return true;
    }
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (elementName(child) == "a") {
            const std::string href = attribute(child, "href");
            if (href.starts_with("#cite") || href.starts_with("#reference") || href.starts_with("#footnote")) return true;
        }
        if (citationSup(child)) return true;
    }
    return false;
}

bool skippedTag(const std::string_view tag) {
    static constexpr std::array tags{"area",   "audio", "aside",  "base",   "button", "canvas", "embed",  "footer",
                                     "form",   "iframe", "input",  "link",   "meta",   "nav",    "noscript", "object",
                                     "option", "script", "select", "source", "style",  "svg",    "template", "track",
                                     "video"};
    return std::ranges::find(tags, tag) != tags.end();
}

bool containerTag(const std::string_view tag) {
    return tag == "article" || tag == "main" || tag == "section" || tag == "div" || tag == "body";
}

bool contentTag(const std::string_view tag) {
    static constexpr std::array tags{"p", "h1", "h2", "h3", "h4", "h5", "h6", "pre", "li", "blockquote", "table"};
    return std::ranges::find(tags, tag) != tags.end();
}

struct TextStats {
    std::size_t text = 0;
    std::size_t link_text = 0;
    std::size_t punctuation = 0;
    std::size_t content_score = 0;
};

void addTextStats(TextStats& stats, const std::string_view text, const bool in_link) {
    const std::string normalized = normalizedWhitespace(text);
    stats.text += normalized.size();
    if (in_link) stats.link_text += normalized.size();
    stats.punctuation += static_cast<std::size_t>(std::ranges::count_if(normalized, [](const unsigned char character) {
        return character == '.' || character == ',' || character == ';' || character == ':' || character == '!' ||
               character == '?';
    }));
}

TextStats analyzeNode(lxb_dom_node_t* node, const bool in_link, std::vector<std::pair<lxb_dom_node_t*, double>>& candidates,
                      std::unordered_map<lxb_dom_node_t*, double>& candidate_scores) {
    TextStats total;
    if (node == nullptr) return total;
    if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
        auto* text = reinterpret_cast<lxb_dom_text_t*>(node);
        addTextStats(total, bytesView(text->char_data.data.data, text->char_data.data.length), in_link);
        return total;
    }
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return total;

    const std::string tag = elementName(node);
    if (!tag.empty() && (skippedTag(tag) || hiddenElement(node) || negativeMarker(node))) return total;
    const bool child_in_link = in_link || tag == "a";

    std::size_t child_content_score = 0;
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
        TextStats child_stats = analyzeNode(child, child_in_link, candidates, candidate_scores);
        total.text += child_stats.text;
        total.link_text += child_stats.link_text;
        total.punctuation += child_stats.punctuation;
        child_content_score += child_stats.content_score;
    }

    std::size_t own_score = 0;
    if (contentTag(tag) && total.text >= 18) {
        const double link_density =
            total.text == 0 ? 1.0 : static_cast<double>(total.link_text) / static_cast<double>(total.text);
        if (link_density < 0.72) {
            own_score = std::min<std::size_t>(total.text, 4000) + total.punctuation * 4;
            if (tag == "pre" || tag == "table") own_score += 160;
            if (tag == "blockquote") own_score += 40;
            if (tag == "h1" || tag == "h2" || tag == "h3") own_score += 80;
            if (link_density > 0.35) own_score /= 2;
        }
    }
    total.content_score = child_content_score + own_score;

    if (containerTag(tag) && total.text >= 40) {
        double score = static_cast<double>(total.content_score);
        const double link_density =
            total.text == 0 ? 1.0 : static_cast<double>(total.link_text) / static_cast<double>(total.text);
        if (link_density > 0.45) score *= 0.3;
        if (positiveMarker(node)) score *= 1.35;
        if (negativeMarker(node)) score *= 0.2;
        if (tag == "article" || tag == "main" || attribute(node, "role") == "main") score *= 1.45;
        if (tag == "body") score *= 0.55;
        if (score > 0) {
            candidates.emplace_back(node, score);
            candidate_scores[node] = score;
        }
    }
    return total;
}

std::pair<lxb_dom_node_t*, double> bestCandidateInSubtree(
    lxb_dom_node_t* node, const std::unordered_map<lxb_dom_node_t*, double>& candidate_scores) {
    std::pair<lxb_dom_node_t*, double> best{nullptr, 0.0};
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        const auto found = candidate_scores.find(child);
        if (found != candidate_scores.end() && found->second > best.second) best = {child, found->second};
        std::pair<lxb_dom_node_t*, double> descendant = bestCandidateInSubtree(child, candidate_scores);
        if (descendant.first != nullptr && descendant.second > best.second) best = descendant;
    }
    return best;
}

lxb_dom_node_t* chooseContentRoot(lxb_html_document_t* document) {
    lxb_dom_node_t* document_node = reinterpret_cast<lxb_dom_node_t*>(document);
    std::vector<std::pair<lxb_dom_node_t*, double>> candidates;
    std::unordered_map<lxb_dom_node_t*, double> candidate_scores;
    analyzeNode(document_node, false, candidates, candidate_scores);
    if (candidates.empty()) return reinterpret_cast<lxb_dom_node_t*>(lxb_html_document_body_element(document));

    auto best = std::ranges::max_element(candidates, {}, [](const auto& candidate) { return candidate.second; });
    lxb_dom_node_t* selected = best->first;
    double selected_score = best->second;
    for (const auto& [candidate, score] : candidates) {
        const std::string candidate_tag = elementName(candidate);
        const bool semantic = candidate_tag == "article" || candidate_tag == "main" || attribute(candidate, "role") == "main";
        if (semantic && score >= std::max(300.0, best->second * 0.25) && score > selected_score * 0.5) {
            selected = candidate;
            selected_score = score;
            break;
        }
    }
    while (selected != nullptr) {
        const auto [descendant, descendant_score] = bestCandidateInSubtree(selected, candidate_scores);
        if (descendant == nullptr || descendant_score < selected_score * 0.72) break;
        selected = descendant;
        selected_score = descendant_score;
    }
    return selected != nullptr ? selected : reinterpret_cast<lxb_dom_node_t*>(lxb_html_document_body_element(document));
}

std::string extractPdfText(const std::string& body) {
    std::unique_ptr<poppler::document> document(
        poppler::document::load_from_raw_data(body.data(), static_cast<int>(body.size())));
    if (!document) return {};
    std::string output;
    const int pages = document->pages();
    for (int index = 0; index < pages; ++index) {
        std::unique_ptr<poppler::page> page(document->create_page(index));
        if (!page) continue;
        const poppler::byte_array bytes = page->text().to_utf8();
        if (!bytes.empty()) {
            output.append(bytes.data(), bytes.size());
            output.push_back('\n');
        }
    }
    return output;
}

std::string collapseInline(std::string text) {
    return normalizedWhitespace(text);
}

struct Renderer {
    std::string base_url;

    std::string resolveUrl(const std::string& href) const {
        if (href.empty() || href.starts_with('#') || href.starts_with("javascript:") || href.starts_with("mailto:")) return {};
        if (href.starts_with("http://") || href.starts_with("https://")) return href;
        const std::size_t scheme_end = base_url.find("://");
        if (scheme_end == std::string::npos) return href;
        const std::string scheme = base_url.substr(0, scheme_end);
        const std::size_t authority_start = scheme_end + 3;
        const std::size_t path_start = base_url.find('/', authority_start);
        const std::string origin = base_url.substr(0, path_start);
        if (href.starts_with("//")) return scheme + ":" + href;
        if (href.starts_with('/')) return origin + href;
        std::string base_path = path_start == std::string::npos ? "/" : base_url.substr(path_start);
        const std::size_t query = base_path.find_first_of("?#");
        if (query != std::string::npos) base_path.resize(query);
        const std::size_t slash = base_path.find_last_of('/');
        base_path.resize(slash == std::string::npos ? 1 : slash + 1);
        std::string combined = origin + base_path + href;
        const std::size_t suffix_start = combined.find_first_of("?#", origin.size());
        const std::size_t path_end = suffix_start == std::string::npos ? combined.size() : suffix_start;
        const std::string suffix = combined.substr(path_end);
        const std::string path = combined.substr(origin.size(), path_end - origin.size());
        std::vector<std::string_view> segments;
        std::size_t segment_start = 0;
        while (segment_start <= path.size()) {
            const std::size_t slash_pos = path.find('/', segment_start);
            const std::size_t end = slash_pos == std::string::npos ? path.size() : slash_pos;
            const std::string_view segment = std::string_view(path).substr(segment_start, end - segment_start);
            if (segment == "..") {
                if (!segments.empty()) segments.pop_back();
            } else if (!segment.empty() && segment != ".") {
                segments.push_back(segment);
            }
            if (slash_pos == std::string::npos) break;
            segment_start = slash_pos + 1;
        }
        std::string normalized = origin;
        for (const std::string_view segment : segments) {
            normalized.push_back('/');
            normalized.append(segment);
        }
        if (segments.empty() || path.ends_with('/')) normalized.push_back('/');
        return normalized + suffix;
    }

    void appendInline(lxb_dom_node_t* node, std::string& output, const bool in_link = false) const {
        if (node == nullptr) return;
        if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
            auto* text = reinterpret_cast<lxb_dom_text_t*>(node);
            output.append(bytesView(text->char_data.data.data, text->char_data.data.length));
            return;
        }
        if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) return;
        const std::string tag = elementName(node);
        if (skippedTag(tag) || hiddenElement(node)) return;
        if (tag == "br") {
            output.push_back(explicit_line_break);
            return;
        }
        if (tag == "img") {
            const std::string alt = normalizedWhitespace(attribute(node, "alt"));
            if (!alt.empty()) output += alt;
            return;
        }
        if (tag == "sup" && citationSup(node)) return;
        if (tag == "a" && !in_link) {
            std::string label;
            for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) appendInline(child, label, true);
            label = collapseInline(label);
            const std::string href = resolveUrl(attribute(node, "href"));
            if (!label.empty() && !href.empty() && label != href) {
                output += "[" + label + "](" + href + ")";
            } else if (!href.empty()) {
                output += href;
            } else {
                output += label;
            }
            return;
        }
        const bool code = tag == "code";
        if (code) {
            std::string text;
            rawText(node, text);
            text = collapseInline(text);
            if (!text.empty()) output += "`" + text + "`";
            return;
        }
        const bool strong = tag == "strong" || tag == "b";
        const bool emphasis = tag == "em" || tag == "i";
        if (strong) output += "**";
        if (emphasis) output.push_back('*');
        for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) appendInline(child, output, in_link);
        if (emphasis) output.push_back('*');
        if (strong) output += "**";
    }

    std::string inlineText(lxb_dom_node_t* node) const {
        std::string raw;
        if (node != nullptr) {
            for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) appendInline(child, raw);
        }
        return collapseInline(raw);
    }

    void rawText(lxb_dom_node_t* node, std::string& output) const {
        if (node == nullptr) return;
        if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
            auto* text = reinterpret_cast<lxb_dom_text_t*>(node);
            output.append(bytesView(text->char_data.data.data, text->char_data.data.length));
            return;
        }
        if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) return;
        const std::string tag = elementName(node);
        if (skippedTag(tag) && tag != "script" && tag != "style") return;
        for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) rawText(child, output);
    }

    static void appendBlock(std::string& output, const std::string& block) {
        if (block.empty()) return;
        if (!output.empty() && !output.ends_with("\n\n")) output += "\n\n";
        output += block;
    }

    static std::string markdownEscapeCell(std::string value) {
        std::string escaped;
        escaped.reserve(value.size());
        for (const char character : value) {
            if (character == '|') escaped.push_back('\\');
            escaped.push_back(character);
        }
        std::string flattened;
        flattened.reserve(escaped.size());
        for (const char character : escaped) {
            flattened.push_back(character == '\n' ? ' ' : character);
        }
        return normalizedWhitespace(flattened);
    }

    void collectElements(lxb_dom_node_t* node, const std::string_view wanted, std::vector<lxb_dom_node_t*>& elements) const {
        if (node == nullptr) return;
        if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && elementName(node) == wanted) elements.push_back(node);
        for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) collectElements(child, wanted, elements);
    }

    void renderTable(lxb_dom_node_t* table, std::string& output) const {
        std::vector<lxb_dom_node_t*> rows;
        collectElements(table, "tr", rows);
        std::vector<std::vector<std::string>> rendered_rows;
        std::size_t columns = 0;
        for (lxb_dom_node_t* row : rows) {
            std::vector<std::string> cells;
            for (lxb_dom_node_t* child = row->first_child; child != nullptr; child = child->next) {
                const std::string tag = elementName(child);
                if (tag != "td" && tag != "th") continue;
                cells.push_back(markdownEscapeCell(inlineText(child)));
            }
            columns = std::max(columns, cells.size());
            if (!cells.empty()) rendered_rows.push_back(std::move(cells));
        }
        if (rendered_rows.empty() || columns == 0) return;
        std::string markdown;
        for (std::size_t row_index = 0; row_index < rendered_rows.size(); ++row_index) {
            auto& row = rendered_rows[row_index];
            row.resize(columns);
            markdown += "|";
            for (const std::string& cell : row) markdown += " " + cell + " |";
            markdown.push_back('\n');
            if (row_index == 0) {
                markdown += "|";
                for (std::size_t column = 0; column < columns; ++column) markdown += " --- |";
                markdown.push_back('\n');
            }
        }
        appendBlock(output, markdown);
    }

    std::string listItemInline(lxb_dom_node_t* item) const {
        std::string raw;
        for (lxb_dom_node_t* child = item == nullptr ? nullptr : item->first_child; child != nullptr; child = child->next) {
            const std::string child_tag = elementName(child);
            if (child_tag == "ul" || child_tag == "ol") continue;
            if (child_tag == "p" || child_tag == "div") {
                for (lxb_dom_node_t* nested = child->first_child; nested != nullptr; nested = nested->next) {
                    appendInline(nested, raw);
                }
            } else {
                appendInline(child, raw);
            }
        }
        return collapseInline(raw);
    }

    void renderList(lxb_dom_node_t* list, std::string& output, const bool ordered, const std::size_t depth) const {
        std::string markdown;
        std::size_t index = 1;
        for (lxb_dom_node_t* child = list->first_child; child != nullptr; child = child->next) {
            if (elementName(child) != "li") continue;
            const std::string text = listItemInline(child);
            if (!text.empty()) {
                markdown += std::string(depth * 2, ' ');
                if (ordered) {
                    markdown += std::to_string(index) + ". ";
                } else {
                    markdown += "- ";
                }
                markdown += text;
                markdown.push_back('\n');
            }
            ++index;
            for (lxb_dom_node_t* nested = child->first_child; nested != nullptr; nested = nested->next) {
                const std::string nested_tag = elementName(nested);
                if (nested_tag != "ul" && nested_tag != "ol") continue;
                std::string nested_markdown;
                renderList(nested, nested_markdown, nested_tag == "ol", depth + 1);
                markdown += nested_markdown;
            }
        }
        appendBlock(output, markdown);
    }

    static std::string codeLanguage(lxb_dom_node_t* pre) {
        const auto from_class = [](const std::string& classes) {
            for (std::string_view prefix : {"language-", "lang-"}) {
                const std::size_t start = classes.find(prefix);
                if (start == std::string::npos) continue;
                const std::size_t value_start = start + prefix.size();
                const std::size_t value_end = classes.find_first_of(" \t", value_start);
                return classes.substr(value_start, value_end == std::string::npos ? value_end : value_end - value_start);
            }
            return std::string{};
        };
        std::string language = from_class(attribute(pre, "class"));
        if (!language.empty()) return language;
        for (lxb_dom_node_t* child = pre == nullptr ? nullptr : pre->first_child; child != nullptr; child = child->next) {
            if (elementName(child) != "code") continue;
            language = from_class(attribute(child, "class"));
            if (!language.empty()) return language;
        }
        return {};
    }

    void renderBlock(lxb_dom_node_t* node, std::string& output, const std::size_t depth = 0) const {
        if (node == nullptr || node->type != LXB_DOM_NODE_TYPE_ELEMENT) return;
        const std::string tag = elementName(node);
        if (skippedTag(tag) || hiddenElement(node)) return;
        if (negativeMarker(node) && tag != "article" && tag != "main") return;

        if (tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6') {
            const std::string text = inlineText(node);
            if (!text.empty()) appendBlock(output, std::string(static_cast<std::size_t>(tag[1] - '0'), '#') + " " + text);
            return;
        }
        if (tag == "p") {
            const std::string text = inlineText(node);
            if (text.size() >= 2) appendBlock(output, text);
            return;
        }
        if (tag == "dt" || tag == "summary") {
            const std::string text = inlineText(node);
            if (!text.empty()) appendBlock(output, "**" + text + "**");
            return;
        }
        if (tag == "dd") {
            const std::string text = inlineText(node);
            if (!text.empty()) appendBlock(output, text);
            return;
        }
        if (tag == "pre") {
            std::string code;
            rawText(node, code);
            while (!code.empty() && (code.front() == '\n' || code.front() == '\r')) code.erase(code.begin());
            while (!code.empty() && (code.back() == '\n' || code.back() == '\r')) code.pop_back();
            if (!code.empty()) appendBlock(output, "```" + codeLanguage(node) + "\n" + code + "\n```");
            return;
        }
        if (tag == "table") {
            renderTable(node, output);
            return;
        }
        if (tag == "ul" || tag == "ol") {
            renderList(node, output, tag == "ol", depth);
            return;
        }
        if (tag == "blockquote") {
            std::string nested;
            renderChildren(node, nested, depth);
            std::string quoted;
            std::size_t start = 0;
            while (start < nested.size()) {
                const std::size_t end = nested.find('\n', start);
                quoted += "> " + nested.substr(start, end == std::string::npos ? end : end - start) + "\n";
                if (end == std::string::npos) break;
                start = end + 1;
            }
            appendBlock(output, quoted);
            return;
        }
        if (tag == "hr") {
            appendBlock(output, "---");
            return;
        }
        renderChildren(node, output, depth);
    }

    void renderChildren(lxb_dom_node_t* node, std::string& output, const std::size_t depth = 0) const {
        for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
            if (child->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                renderBlock(child, output, depth);
            } else if (child->type == LXB_DOM_NODE_TYPE_TEXT) {
                auto* text = reinterpret_cast<lxb_dom_text_t*>(child);
                const std::string direct = normalizedWhitespace(bytesView(text->char_data.data.data, text->char_data.data.length));
                if (direct.size() >= 30) appendBlock(output, direct);
            }
        }
    }
};

std::string extractJsonTextField(const std::string_view json, const std::string_view field) {
    const std::string key = "\"" + std::string(field) + "\"";
    const std::size_t key_position = json.find(key);
    if (key_position == std::string_view::npos) return {};
    const std::size_t colon = json.find(':', key_position + key.size());
    if (colon == std::string_view::npos) return {};
    std::size_t position = colon + 1;
    microcodex::json::skipWhitespace(json, position);
    auto parsed = microcodex::json::parseJsonString(json, position);
    return parsed ? std::move(*parsed) : std::string{};
}

void findJsonLd(lxb_dom_node_t* node, std::string& article_body) {
    if (node == nullptr || !article_body.empty()) return;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && elementName(node) == "script") {
        const std::string type = lower(attribute(node, "type"));
        if (type.find("ld+json") != std::string::npos) {
            const std::string script = nodeText(node);
            article_body = extractJsonTextField(script, "articleBody");
            if (article_body.empty()) article_body = extractJsonTextField(script, "text");
        }
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) findJsonLd(child, article_body);
}

std::string firstMetaContent(lxb_dom_node_t* node, const std::string_view wanted) {
    if (node == nullptr) return {};
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && elementName(node) == "meta") {
        const std::string key = lower(attribute(node, "name").empty() ? attribute(node, "property") : attribute(node, "name"));
        if (key == wanted) return attribute(node, "content");
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
        std::string found = firstMetaContent(child, wanted);
        if (!found.empty()) return found;
    }
    return {};
}

bool queryStopWord(const std::string_view term) {
    static constexpr std::array words{
        "the", "and", "for", "that", "this", "with", "from", "their", "theirs", "they", "them", "was", "were",
        "are", "is", "of", "in", "on", "at", "to", "as", "by", "or", "be", "had", "has", "have", "who", "what",
        "which", "when", "where", "how", "his", "her", "its", "it", "he", "she", "one", "more", "than", "after",
        "before", "between", "inclusive", "about", "into", "would", "could", "should", "there", "these", "those",
    };
    return std::ranges::find(words, term) != words.end();
}

std::string queryStem(std::string term) {
    if (term.size() > 6 && term.ends_with("ies")) term.resize(term.size() - 3);
    if (term.size() > 6 && term.ends_with("ing")) term.resize(term.size() - 3);
    if (term.size() > 5 && term.ends_with("ed")) term.resize(term.size() - 2);
    if (term.size() > 5 && term.ends_with('s')) term.pop_back();
    return term;
}

void addQueryTerm(std::vector<std::string>& terms, std::string term) {
    if (term.size() < 3 || queryStopWord(term)) return;
    term = queryStem(std::move(term));
    if (term.size() >= 3 && !queryStopWord(term) && std::ranges::find(terms, term) == terms.end()) terms.push_back(std::move(term));
}

std::vector<std::string> queryTerms(const std::string& query) {
    std::vector<std::string> terms;
    std::string current;
    for (const char raw_character : lower(query)) {
        const auto character = static_cast<unsigned char>(raw_character);
        if (std::isalnum(character) != 0) {
            current.push_back(static_cast<char>(character));
        } else {
            addQueryTerm(terms, std::move(current));
            current.clear();
        }
    }
    addQueryTerm(terms, std::move(current));
    return terms;
}

std::string filterForQuery(const std::string& markdown, const std::string& query) {
    const std::vector<std::string> terms = queryTerms(query);
    if (terms.empty()) return markdown;
    std::vector<std::string> blocks;
    std::string current_block;
    bool in_fence = false;
    std::size_t line_start = 0;
    while (line_start <= markdown.size()) {
        std::size_t line_end = markdown.find('\n', line_start);
        if (line_end == std::string::npos) line_end = markdown.size();
        const std::string_view line = std::string_view(markdown).substr(line_start, line_end - line_start);
        if (line.starts_with("```")) in_fence = !in_fence;
        if (line.empty() && !in_fence) {
            if (!current_block.empty()) blocks.push_back(std::move(current_block));
            current_block.clear();
        } else {
            if (!current_block.empty()) current_block.push_back('\n');
            current_block.append(line);
        }
        if (line_end == markdown.size()) break;
        line_start = line_end + 1;
    }
    if (!current_block.empty()) blocks.push_back(std::move(current_block));
    std::vector<std::vector<std::string>> sections;
    std::vector<std::string> current_section;
    const auto is_heading = [](const std::string& block) { return block.starts_with('#'); };
    for (const std::string& block : blocks) {
        if (is_heading(block) && !current_section.empty()) {
            sections.push_back(std::move(current_section));
            current_section.clear();
        }
        current_section.push_back(block);
    }
    if (!current_section.empty()) sections.push_back(std::move(current_section));

    const auto matches_query = [&terms](const std::string& text) {
        const std::string lowercase = lower(text);
        return std::ranges::any_of(terms, [&lowercase](const std::string& term) {
            return lowercase.find(term) != std::string::npos;
        });
    };
    const auto structural_block = [](const std::string& block) {
        return block.starts_with("```") || block.starts_with("- ") || block.starts_with("|") || block.starts_with("> ") ||
               (block.size() > 2 && std::isdigit(static_cast<unsigned char>(block.front())) != 0 && block[1] == '.');
    };

    std::string filtered;
    for (const std::vector<std::string>& section : sections) {
        const bool has_heading = !section.empty() && is_heading(section.front());
        const std::string& heading = has_heading ? section.front() : blocks.front();
        if (has_heading && matches_query(heading)) {
            for (const std::string& block : section) Renderer::appendBlock(filtered, block);
            continue;
        }
        std::vector<bool> included(section.size(), false);
        const std::size_t first_content = has_heading ? 1 : 0;
        for (std::size_t index = first_content; index < section.size(); ++index) {
            if (!matches_query(section[index])) continue;
            included[index] = true;
            if (index > first_content) included[index - 1] = true;
            if (index + 1 < section.size() && structural_block(section[index + 1])) included[index + 1] = true;
        }
        bool heading_emitted = false;
        for (std::size_t index = first_content; index < section.size(); ++index) {
            if (!included[index]) continue;
            if (has_heading && !heading_emitted) {
                Renderer::appendBlock(filtered, heading);
                heading_emitted = true;
            }
            Renderer::appendBlock(filtered, section[index]);
        }
    }
    return filtered.empty() ? markdown : filtered;
}

std::expected<std::string, std::string> validatedUrl(std::string url) {
    while (!url.empty() && std::isspace(static_cast<unsigned char>(url.front())) != 0) url.erase(0, 1);
    while (!url.empty() && std::isspace(static_cast<unsigned char>(url.back())) != 0) url.pop_back();
    const std::size_t fragment = url.find('#');
    if (fragment != std::string::npos) url.resize(fragment);
    if (url.empty() || url.size() > 4096) return std::unexpected("URL is empty or too long");
    if (std::ranges::any_of(url, [](const unsigned char character) { return character <= 0x20 || character == 0x7f; })) {
        return std::unexpected("URL contains whitespace or control characters");
    }
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return std::unexpected("URL must start with http:// or https://");
    const std::string scheme = lower(std::string_view(url).substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") return std::unexpected("Only http:// and https:// URLs are supported");
    const std::size_t authority_start = scheme_end + 3;
    const std::size_t authority_end = url.find_first_of("/?", authority_start);
    const std::string authority = url.substr(authority_start, authority_end == std::string::npos ? authority_end : authority_end - authority_start);
    if (authority.empty()) return std::unexpected("URL has no host");
    if (authority.find('@') != std::string::npos) return std::unexpected("URLs with embedded credentials are not allowed");
    std::string host;
    if (authority.starts_with('[')) {
        const std::size_t closing = authority.find(']');
        if (closing == std::string::npos) return std::unexpected("URL host is malformed");
        host = lower(authority.substr(1, closing - 1));
        if (host == "::1" || host.starts_with("fe80:") || host.starts_with("fc") || host.starts_with("fd") ||
            host.starts_with("::ffff:127.") || host.starts_with("::ffff:10.") || host.starts_with("::ffff:192.168.")) {
            return std::unexpected("Private and loopback addresses are not allowed");
        }
    } else {
        host = lower(authority.substr(0, authority.find(':')));
    }
    if (host.empty()) return std::unexpected("URL has no host");
    if (host == "localhost" || host.ends_with(".localhost") || host == "0.0.0.0" || host.starts_with("127.") ||
        host.starts_with("10.") || host.starts_with("192.168.") || host.starts_with("169.254.")) {
        return std::unexpected("Private and loopback addresses are not allowed");
    }
    if (host.starts_with("172.")) {
        int value = 0;
        const auto [end, error] = std::from_chars(host.data() + 4, host.data() + host.size(), value);
        if (error == std::errc{} && end != host.data() + host.size() && value >= 16 && value <= 31) {
            return std::unexpected("Private and loopback addresses are not allowed");
        }
    }
    return url;
}

std::string sliceOutput(const std::string& content, const std::size_t offset, const std::size_t max_characters) {
    if (offset >= content.size()) return {};
    std::size_t begin = offset;
    while (begin < content.size() && (static_cast<unsigned char>(content[begin]) & 0xc0U) == 0x80U) ++begin;
    const std::size_t remaining = content.size() - begin;
    std::size_t length = std::min(remaining, std::min(max_characters, maximum_output_characters));
    while (length > 0 && begin + length < content.size() &&
           (static_cast<unsigned char>(content[begin + length]) & 0xc0U) == 0x80U) {
        --length;
    }
    std::string output = content.substr(begin, length);
    if (begin + length < content.size()) {
        output += "\n\n[truncated; use offset=" + std::to_string(begin + length) + " to continue]";
    }
    return output;
}

std::expected<ToolResult, std::string> executeWebFetch(const ToolArguments& arguments, const std::stop_token stop_token) {
    auto url = arguments.string("url");
    if (!url) return std::unexpected(url.error());
    auto query = arguments.optionalString("query");
    if (!query) return std::unexpected(query.error());
    auto max_characters = arguments.size("max_chars", default_maximum_characters);
    if (!max_characters) return std::unexpected(max_characters.error());
    auto offset = arguments.size("offset", 0);
    if (!offset) return std::unexpected(offset.error());
    auto raw = arguments.boolean("raw", false);
    if (!raw) return std::unexpected(raw.error());
    auto valid_url = validatedUrl(std::move(*url));
    if (!valid_url) return std::unexpected(valid_url.error());
    if (*max_characters == 0) return std::unexpected("max_chars must be greater than zero");
    if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");

    const std::array<std::string, 2> headers{
        "Accept: text/html,application/xhtml+xml,text/plain,application/json,application/xml;q=0.8,*/*;q=0.5",
        "Accept-Language: en-US,en;q=0.8",
    };
    auto response = performHttpRequest({.method = HttpMethod::Get,
                                        .url = *valid_url,
                                        .headers = headers,
                                        .body = {},
                                        .idle_timeout_seconds = 8,
                                        .total_timeout_seconds = 15,
                                        .maximum_response_bytes = maximum_fetch_bytes,
                                        .stop_token = stop_token,
                                        .redirect_limit = 5,
                                        .user_agent = browser_user_agent});
    if (!response) return std::unexpected(response.error());
    if (response->status < 200 || response->status >= 300) {
        return std::unexpected("Fetch returned HTTP " + std::to_string(response->status));
    }
    if (response->body.empty()) return std::unexpected("Fetch returned an empty response");

    const std::string content_type = lower(response->content_type);
    const bool pdf = content_type.find("pdf") != std::string::npos || response->body.starts_with("%PDF-");
    const bool html = !pdf && (content_type.find("html") != std::string::npos ||
                               response->body.find_first_of("<") != std::string::npos);
    std::string content;
    std::string title;
    std::string description;
    std::string author;
    if (pdf) {
        content = extractPdfText(response->body);
        if (content.empty()) return std::unexpected("No readable PDF text could be extracted");
    } else if (!html || *raw) {
        content = response->body;
    } else {
        HtmlDocumentPtr document(lxb_html_document_create());
        if (!document) return std::unexpected("Could not allocate HTML parser");
        if (lxb_html_document_parse(document.get(), reinterpret_cast<const lxb_char_t*>(response->body.data()),
                                    response->body.size()) != LXB_STATUS_OK) {
            return std::unexpected("Could not parse HTML document");
        }
        lxb_dom_node_t* document_node = reinterpret_cast<lxb_dom_node_t*>(document.get());
        std::size_t title_length = 0;
        const lxb_char_t* raw_title = lxb_html_document_title(document.get(), &title_length);
        title = normalizedWhitespace(bytesView(raw_title, title_length));
        description = normalizedWhitespace(firstMetaContent(document_node, "description"));
        if (description.empty()) description = normalizedWhitespace(firstMetaContent(document_node, "og:description"));
        author = normalizedWhitespace(firstMetaContent(document_node, "author"));
        if (author.empty()) author = normalizedWhitespace(firstMetaContent(document_node, "article:author"));

        lxb_dom_node_t* root = chooseContentRoot(document.get());
        Renderer renderer{.base_url = response->effective_url.empty() ? *valid_url : response->effective_url};
        renderer.renderChildren(root, content);
        if (content.size() < 240) {
            std::string json_body;
            findJsonLd(document_node, json_body);
            if (json_body.size() > content.size()) content = normalizedWhitespace(json_body);
        }
        if (content.empty()) return std::unexpected("No readable main content could be extracted");
    }

    if (!query->empty()) content = filterForQuery(content, *query);
    content = sliceOutput(content, *offset, *max_characters);

    std::string output;
    output += "Source: " + (response->effective_url.empty() ? *valid_url : response->effective_url) + "\n";
    output += "Status: " + std::to_string(response->status) + "\n";
    if (!title.empty()) output += "Title: " + title + "\n";
    if (!description.empty()) output += "Description: " + description + "\n";
    if (!author.empty()) output += "Author: " + author + "\n";
    output += "\n" + content;
    return ToolResult{.output = std::move(output), .edit = {}};
}

class WebFetchTool final : public ToolBase {
public:
    [[nodiscard]] std::string_view name() const override { return "web_fetch"; }

    [[nodiscard]] std::string toJsonString() const override {
        return detail::toolJsonString({
            .name = "web_fetch",
            .description = "Fetch a public web page or text resource and return clean structural Markdown. Extracts main content rather than page chrome when possible. Use query to focus relevant sections, and max_chars/offset to page large results.",
            .parameters = R"({"type":"object","properties":{"url":{"type":"string","description":"Public http:// or https:// URL to fetch."},"query":{"type":"string","description":"Optional topic used to select relevant extracted sections."},"max_chars":{"type":"integer","minimum":1,"maximum":60000,"default":20000},"offset":{"type":"integer","minimum":0,"default":0},"raw":{"type":"boolean","default":false,"description":"Return the response body without main-content extraction."}},"required":["url"],"additionalProperties":false})",
        });
    }

    [[nodiscard]] std::expected<ToolResult, std::string> executeJson(const std::string_view arguments,
                                                                     const std::stop_token stop_token) const override {
        return executeWebFetch(ToolArguments{arguments}, stop_token);
    }

    [[nodiscard]] std::optional<std::chrono::seconds> timeout() const override { return std::chrono::seconds(25); }
};

}  // namespace

std::shared_ptr<const ToolBase> makeWebFetchTool() { return std::make_shared<WebFetchTool>(); }

}  // namespace microcodex
