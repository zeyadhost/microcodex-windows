// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "web_fetch.h"

#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/dom/interfaces/element.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/dom/interfaces/text.h>
#include <lexbor/html/interfaces/document.h>
#ifdef _WIN32
#include <windows.h>
#endif
#ifndef MICROCODEX_NO_CDP
#include <curl/curl.h>
#include <curl/websockets.h>
#endif
#ifdef MICROCODEX_NO_POPPLER
#else
#include <poppler/cpp/poppler-document.h>
#endif
#ifndef MICROCODEX_NO_POPPLER
#include <poppler/cpp/poppler-page.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <thread>
#include <optional>
#include <regex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "bash.h"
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

bool negativeMarker(lxb_dom_node_t* node, const bool keep_comments = false) {
    static constexpr std::array markers{
        "advert",   "banner",  "breadcrumb", "cookie", "comment", "footer",   "header",  "menu",
        "modal",    "nav",     "newsletter", "popup",   "promo",   "citation", "footnote",
        "bibliography", "related", "share",   "sidebar", "social",   "sponsor", "subscribe",  "toolbar",
        "ambox",    "catlinks", "hatnote",  "navbox",   "noprint", "print",   "swatch",  "upsell",
        "crosssell", "cross-sell", "essentials", "widget",   "trending", "popular", "paywall", "byline",  "dateline",
        "post-tags", "taglist",  "author",   "caption",  "staff",
    };
    const std::string markers_text = identityMarkers(node);
    const std::string tag = elementName(node);
    if (tag == "aside") return true;
    if ((tag == "ol" || tag == "ul" || tag == "section" || tag == "div") &&
        containsWordish(markers_text, "references")) {
        return true;
    }
    const bool elementor_content = markers_text.find("elementor") != std::string::npos;
    return std::ranges::any_of(markers, [&markers_text, keep_comments, elementor_content](const std::string_view marker) {
        if (elementor_content && (marker == "widget" || marker == "essential")) return false;
        return !(keep_comments && marker == "comment") && containsWordish(markers_text, marker);
    });
}

bool semanticContentNode(lxb_dom_node_t* node, const bool keep_comments = false) {
    const std::string tag = elementName(node);
    const std::string markers = identityMarkers(node);
    if ((tag == "article" || tag == "main" || attribute(node, "role") == "main")) {
        if (!keep_comments && (markers.find("comment") != std::string::npos || markers.find("reply") != std::string::npos)) return false;
        return true;
    }
    return markers.find("entry-content") != std::string::npos ||
           markers.find("entry-header") != std::string::npos ||
           markers.find("entry-title") != std::string::npos ||
           markers.find("post-title") != std::string::npos ||
           markers.find("article-header") != std::string::npos ||
           markers.find("header-container") != std::string::npos ||
           markers.find("catheader") != std::string::npos ||
           markers.find("category-description") != std::string::npos ||
           markers.find("category-content") != std::string::npos ||
           markers.find("page-header") != std::string::npos ||
           markers.find("article-content") != std::string::npos ||
           markers.find("main-content") != std::string::npos ||
           markers.find("post-content") != std::string::npos ||
           markers.find("content-body") != std::string::npos ||
           markers.find("posttext") != std::string::npos ||
           markers.find("postitem") != std::string::npos ||
           markers.find("message-body") != std::string::npos ||
           markers.find("bbwrapper") != std::string::npos ||
           markers.find("grid-item") != std::string::npos ||
           markers.find("product-card") != std::string::npos ||
           markers.find("product-tile") != std::string::npos ||
           markers.find("product-item") != std::string::npos ||
           markers.find("collection-item") != std::string::npos ||
           markers.find("catalog-selection") != std::string::npos ||
           markers.find("tutor-card") != std::string::npos ||
           markers.find("lc-event") != std::string::npos;
}

bool hasSemanticContentDescendant(lxb_dom_node_t* node, const bool keep_comments = false) {
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        if (semanticContentNode(child, keep_comments) || hasSemanticContentDescendant(child, keep_comments)) return true;
    }
    return false;
}

bool substantialContentNode(lxb_dom_node_t* node) {
    const std::string tag = elementName(node);
    static constexpr std::array tags{"p", "h1", "h2", "h3", "h4", "h5", "h6", "pre", "li", "blockquote", "table", "dt", "dd"};
    if (std::ranges::find(tags, tag) == tags.end()) return false;
    return normalizedWhitespace(nodeText(node)).size() >= 100;
}

bool hasSubstantialContentDescendant(lxb_dom_node_t* node) {
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        if (substantialContentNode(child) || hasSubstantialContentDescendant(child)) return true;
    }
    return false;
}

bool strongNegativeContainer(lxb_dom_node_t* node) {
    static constexpr std::array markers{"advert",  "banner", "breadcrumb", "cookie", "comment", "menu",       "modal",
                                        "newsletter", "popup", "related", "share",   "sidebar",    "social",
                                        "sponsor",  "toolbar", "citation",   "footnote", "bibliography", "swatch", "upsell", "crosssell", "cross-sell", "widget"};
    const std::string markers_text = identityMarkers(node);
    return std::ranges::any_of(markers, [&markers_text](const std::string_view marker) {
        return containsWordish(markers_text, marker);
    });
}

std::size_t visibleTextLength(lxb_dom_node_t* node);

bool boilerplateNode(lxb_dom_node_t* node, const bool keep_comments = false, const bool strict_negative = false) {
    if (!negativeMarker(node, keep_comments) || semanticContentNode(node, keep_comments)) return false;
    if (hasSemanticContentDescendant(node, keep_comments)) {
        if (!strict_negative || !strongNegativeContainer(node) || visibleTextLength(node) >= 1500) return false;
    }
    if (strict_negative && strongNegativeContainer(node)) return true;
    return !hasSubstantialContentDescendant(node);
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
    if (!attribute(node, "hidden").empty()) return true;
    if (lower(attribute(node, "aria-hidden")) == "true") return !hasSubstantialContentDescendant(node);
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

bool formContentNode(lxb_dom_node_t* node) {
    const std::string markers = identityMarkers(node);
    if (markers.find("posttext") != std::string::npos || markers.find("postitem") != std::string::npos ||
        markers.find("message-body") != std::string::npos || markers.find("bbwrapper") != std::string::npos ||
        markers.find("ipscomment") != std::string::npos || markers.find("cpost") != std::string::npos) return true;
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (child->type == LXB_DOM_NODE_TYPE_ELEMENT && formContentNode(child)) return true;
    }
    return false;
}

bool badFormNode(lxb_dom_node_t* node) {
    if (elementName(node) != "form" || formContentNode(node)) return false;
    return !hasSubstantialContentDescendant(node);
}

bool skippedTag(const std::string_view tag) {
    static constexpr std::array tags{"area",   "audio", "base",   "button", "canvas", "embed",  "footer",
                                     "figcaption", "iframe", "input",  "link",   "meta",   "nav",    "noscript", "object",
                                     "option", "script", "select", "source", "style",  "svg",    "template", "track",
                                     "video"};
    return std::ranges::find(tags, tag) != tags.end();
}

bool containerTag(const std::string_view tag) {
    return tag == "article" || tag == "main" || tag == "section" || tag == "div" || tag == "body";
}

bool contentTag(const std::string_view tag) {
    static constexpr std::array tags{"p",  "h1",         "h2",         "h3",         "h4",         "h5",         "h6",
                                     "pre", "li",         "blockquote", "table",      "dt",         "dd"};
    return std::ranges::find(tags, tag) != tags.end();
}

struct TextStats {
    std::size_t text = 0;
    std::size_t link_text = 0;
    std::size_t punctuation = 0;
    std::size_t direct_text = 0;
    std::size_t direct_punctuation = 0;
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

bool direct_text_significant(const TextStats& stats) {
    if (stats.direct_text < 45) return false;
    const double link_density = stats.text == 0 ? 1.0 : static_cast<double>(stats.link_text) / static_cast<double>(stats.text);
    return link_density < 0.65;
}

std::size_t countSubstantialArticleDescendants(lxb_dom_node_t* node) {
    std::size_t count = 0;
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        if (elementName(child) == "article" && visibleTextLength(child) >= 600) ++count;
        count += countSubstantialArticleDescendants(child);
    }
    return count;
}

std::size_t countTagDescendants(lxb_dom_node_t* node, const std::string_view wanted) {
    std::size_t count = 0;
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        if (elementName(child) == wanted) ++count;
        count += countTagDescendants(child, wanted);
    }
    return count;
}

TextStats analyzeNode(lxb_dom_node_t* node, const bool in_link, std::vector<std::pair<lxb_dom_node_t*, double>>& candidates,
                      std::unordered_map<lxb_dom_node_t*, double>& candidate_scores, const bool keep_comments = false,
                      const bool strict_negative = false) {
    TextStats total;
    if (node == nullptr) return total;
    if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
        auto* text = reinterpret_cast<lxb_dom_text_t*>(node);
        addTextStats(total, bytesView(text->char_data.data.data, text->char_data.data.length), in_link);
        return total;
    }
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return total;

    const std::string tag = elementName(node);
    if (!tag.empty() && (skippedTag(tag) || badFormNode(node) || hiddenElement(node) || boilerplateNode(node, keep_comments, strict_negative))) return total;
    const bool child_in_link = in_link || tag == "a";

    std::size_t child_content_score = 0;
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
        TextStats child_stats = analyzeNode(child, child_in_link, candidates, candidate_scores, keep_comments, strict_negative);
        total.text += child_stats.text;
        total.link_text += child_stats.link_text;
        total.punctuation += child_stats.punctuation;
        if (child->type == LXB_DOM_NODE_TYPE_TEXT && !child_in_link) {
            total.direct_text += child_stats.text;
            total.direct_punctuation += child_stats.punctuation;
        }
        child_content_score += child_stats.content_score;
    }

    std::size_t repeated_item_score = 0;
    if (containerTag(tag)) {
        struct RepeatedGroup {
            std::size_t count = 0;
            std::size_t text = 0;
        };
        std::unordered_map<std::string, RepeatedGroup> groups;
        for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
            if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
            const std::string child_tag = elementName(child);
            if (skippedTag(child_tag) || hiddenElement(child) || boilerplateNode(child, keep_comments, strict_negative)) continue;
            const std::string child_text = normalizedWhitespace(nodeText(child));
            if (child_text.size() < 8 || child_text.size() > 1200) continue;
            std::string key = child_tag + "|" + attribute(child, "class");
            auto& group = groups[key];
            ++group.count;
            group.text += child_text.size();
        }
        for (const auto& [key, group] : groups) {
            if (group.count < 3 || group.text < 120) continue;
            repeated_item_score = std::max(repeated_item_score, std::min<std::size_t>(group.text, 3000) + group.count * 50);
        }
    }

    std::size_t own_score = 0;
    if (repeated_item_score > 0) own_score = repeated_item_score;
    if (contentTag(tag) && total.text >= 18) {
        const double link_density =
            total.text == 0 ? 1.0 : static_cast<double>(total.link_text) / static_cast<double>(total.text);
        if (link_density < 0.72) {
            own_score = std::max(own_score, std::min<std::size_t>(total.text, 4000) + total.punctuation * 4);
            if (tag == "pre" || tag == "table") own_score += 160;
            if (tag == "blockquote") own_score += 40;
            if (tag == "h1" || tag == "h2" || tag == "h3") own_score += 80;
            if (link_density > 0.35) own_score /= 2;
        }
    } else if ((tag == "div" || tag == "section" || tag == "td" || tag == "article") && direct_text_significant(total)) {
        own_score = std::max(own_score, std::min<std::size_t>(total.direct_text, 1600) + total.direct_punctuation * 3);
    }
    total.content_score = child_content_score + own_score;

    if (containerTag(tag) && total.text >= 40) {
        double score = static_cast<double>(total.content_score);
        const double link_density =
            total.text == 0 ? 1.0 : static_cast<double>(total.link_text) / static_cast<double>(total.text);
        if (link_density > 0.45) score *= repeated_item_score > 0 ? 0.75 : 0.3;
        if (positiveMarker(node)) score *= 1.35;
        if (negativeMarker(node, keep_comments)) score *= 0.2;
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

bool ancestorNode(lxb_dom_node_t* ancestor, lxb_dom_node_t* node) {
    for (lxb_dom_node_t* current = node == nullptr ? nullptr : node->parent; current != nullptr; current = current->parent) {
        if (current == ancestor) return true;
    }
    return false;
}

bool semanticHeaderNode(lxb_dom_node_t* node) {
    const std::string markers = identityMarkers(node);
    static constexpr std::array needles{"entry-header", "entry-title", "post-title", "article-header", "header-container",
                                        "catheader", "category-description", "category-content", "page-header"};
    return std::ranges::any_of(needles, [&markers](const std::string_view needle) { return markers.find(needle) != std::string::npos; });
}

void collectSemanticHeaders(lxb_dom_node_t* node, lxb_dom_node_t* root, std::vector<lxb_dom_node_t*>& output, const bool inside_semantic = false) {
    if (node == nullptr) return;
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return;
    const bool is_semantic = node->type == LXB_DOM_NODE_TYPE_ELEMENT && semanticHeaderNode(node);
    if (is_semantic && !inside_semantic && node != root && !ancestorNode(node, root) && !ancestorNode(root, node)) {
        const std::size_t text_length = normalizedWhitespace(nodeText(node)).size();
        if (text_length >= 80 && text_length <= 6000) {
            output.push_back(node);
            return;
        }
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) collectSemanticHeaders(child, root, output, inside_semantic || is_semantic);
}

std::size_t visibleNonLinkText(lxb_dom_node_t* node, const bool in_link = false) {
    if (node == nullptr) return 0;
    if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
        if (in_link) return 0;
        auto* text = reinterpret_cast<lxb_dom_text_t*>(node);
        return normalizedWhitespace(bytesView(text->char_data.data.data, text->char_data.data.length)).size();
    }
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return 0;
    const std::string tag = elementName(node);
    if (!tag.empty() && (skippedTag(tag) || hiddenElement(node))) return 0;
    std::size_t total = 0;
    const bool child_link = in_link || tag == "a";
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) total += visibleNonLinkText(child, child_link);
    return total;
}

void collectSubstantialArticles(lxb_dom_node_t* node, std::vector<lxb_dom_node_t*>& output) {
    if (node == nullptr) return;
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        const bool semantic_body = [&]() {
            const std::string markers = identityMarkers(node);
            if (negativeMarker(const_cast<lxb_dom_node_t*>(node))) return false;
            static constexpr std::array needles{"entry-content", "post-content", "article-content", "content-body", "article-body",
                                                "post-body", "story-body", "articleBody"};
            return std::ranges::any_of(needles, [&markers](const std::string_view needle) { return markers.find(needle) != std::string::npos; });
        }();
        if ((elementName(node) == "article" || semantic_body) && visibleTextLength(node) >= 1500) {
            output.push_back(node);
            return;
        }
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) collectSubstantialArticles(child, output);
}

lxb_dom_node_t* chooseContentRoot(lxb_html_document_t* document, const bool keep_comments = false, const bool strict_negative = false, bool* forced_single_article = nullptr) {
    lxb_dom_node_t* document_node = reinterpret_cast<lxb_dom_node_t*>(document);
    std::vector<std::pair<lxb_dom_node_t*, double>> candidates;
    std::unordered_map<lxb_dom_node_t*, double> candidate_scores;
    analyzeNode(document_node, false, candidates, candidate_scores, keep_comments, strict_negative);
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
    std::vector<lxb_dom_node_t*> substantial_articles;
    collectSubstantialArticles(document_node, substantial_articles);
    if (substantial_articles.size() == 1) {
        lxb_dom_node_t* only = substantial_articles.front();
        if (!negativeMarker(only, keep_comments) && visibleTextLength(only) >= 1500) {
            const std::size_t article_prose = visibleNonLinkText(only);
            const std::size_t document_prose = visibleNonLinkText(document_node);
            if (document_prose == 0 || article_prose * 2 >= document_prose) {
                if (forced_single_article != nullptr) *forced_single_article = true;
                return only;
            }
        }
    }
    while (selected != nullptr) {
        const auto [descendant, descendant_score] = bestCandidateInSubtree(selected, candidate_scores);
        if (descendant == nullptr || descendant_score < selected_score * 0.72) break;
        if (elementName(descendant) == "article" && countSubstantialArticleDescendants(selected) >= 3) break;
        selected = descendant;
        selected_score = descendant_score;
    }
    return selected != nullptr ? selected : reinterpret_cast<lxb_dom_node_t*>(lxb_html_document_body_element(document));
}

int preferredPdfPage(const std::string& url) {
    const std::size_t marker = url.find("#page=");
    if (marker == std::string::npos) return 0;
    const std::size_t start = marker + 6;
    std::size_t end = start;
    while (end < url.size() && url[end] >= '0' && url[end] <= '9') ++end;
    if (end == start) return 0;
    return std::atoi(url.substr(start, end - start).c_str());
}

#ifndef MICROCODEX_NO_POPPLER
std::string extractPdfText(const std::string& body, int preferred_page = 0) {
    std::unique_ptr<poppler::document> document(
        poppler::document::load_from_raw_data(body.data(), static_cast<int>(body.size())));
    if (!document) return {};
    std::string output;
    const int pages = document->pages();
    const int preferred_index = preferred_page > 0 && preferred_page <= pages ? preferred_page - 1 : -1;
    const auto append_page = [&](int index) {
        std::unique_ptr<poppler::page> page(document->create_page(index));
        if (!page) return;
        const poppler::byte_array bytes = page->text(poppler::rectf(), poppler::page::raw_order_layout).to_utf8();
        if (!bytes.empty()) {
            output += "\n[PDF page " + std::to_string(index + 1) + "]\n";
            output.append(bytes.data(), bytes.size());
            output.push_back('\n');
        }
    };
    if (preferred_index >= 0) append_page(preferred_index);
    for (int index = 0; index < pages; ++index) {
        if (index != preferred_index) append_page(index);
    }
    return output;
}
#else
std::string extractPdfText(const std::string&, int = 0) { return {}; }
#endif

std::string collapseInline(std::string text) {
    return normalizedWhitespace(text);
}

bool forumPostContentNode(lxb_dom_node_t* node) {
    const std::string markers = identityMarkers(node);
    static constexpr std::array needles{"post-content", "bbwrapper", "message-body", "posttext", "postitem",
                                        "post-body", "s-prose", "cpost_contentwrap", "cpost-content", "cpost_content", "ipscomment_content"};
    return std::ranges::any_of(needles, [&markers](const std::string_view needle) { return markers.find(needle) != std::string::npos; });
}

bool hasForumPostContentDescendant(lxb_dom_node_t* node) {
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        if (forumPostContentNode(child) || hasForumPostContentDescendant(child)) return true;
    }
    return false;
}

void collectForumPostContent(lxb_dom_node_t* node, std::vector<lxb_dom_node_t*>& output) {
    if (node == nullptr) return;
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && forumPostContentNode(node) && !hasForumPostContentDescendant(node)) {
        output.push_back(node);
        return;
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) collectForumPostContent(child, output);
}

struct EdgeTextStats {
    std::size_t text = 0;
    std::size_t link_text = 0;
    std::size_t links = 0;
};

struct EdgeMeasured {
    lxb_dom_node_t* node = nullptr;
    std::size_t start = 0;
    std::size_t end = 0;
    EdgeTextStats stats;
    std::string tag;
    bool after_heading = false;
};

std::size_t nonWhitespaceLength(const std::string_view text) {
    return static_cast<std::size_t>(std::ranges::count_if(text, [](const unsigned char character) {
        return !std::isspace(character);
    }));
}

bool edgeContentDescendant(lxb_dom_node_t* node) {
    for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        const std::string tag = elementName(child);
        if (tag == "h1" || tag == "h2" || tag == "h3" || tag == "img" || tag == "picture" || tag == "video" ||
            tag == "pre" || tag == "form") return true;
        if (edgeContentDescendant(child)) return true;
    }
    return false;
}

struct EdgeBlockAnalysis {
    std::unordered_set<lxb_dom_node_t*> blocked;

    explicit EdgeBlockAnalysis(lxb_dom_node_t* root) {
        std::vector<EdgeMeasured> measured;
        std::size_t counter = 0;
        measure(root, false, counter, measured);
        const auto prose = [](const EdgeMeasured& item) {
            return (item.tag == "p" || item.tag == "blockquote" || item.tag == "pre" || item.tag == "dd") &&
                   item.stats.text - item.stats.link_text >= 60;
        };
        std::vector<const EdgeMeasured*> anchors;
        std::size_t prose_chars = 0;
        for (const EdgeMeasured& item : measured) {
            if (!prose(item)) continue;
            anchors.push_back(&item);
            prose_chars += item.stats.text - item.stats.link_text;
        }
        if (anchors.size() < 2 || prose_chars < 500) return;
        const std::size_t content_start = std::ranges::min(anchors, {}, [](const EdgeMeasured* item) { return item->start; })->start;
        const std::size_t content_end = std::ranges::max(anchors, {}, [](const EdgeMeasured* item) { return item->end; })->end;
        for (const EdgeMeasured& item : measured) {
            const bool outside = item.end < content_start || item.start > content_end;
            if (!outside || item.after_heading || item.stats.text == 0) continue;
            static constexpr std::array block_tags{"ul", "ol", "menu", "nav", "div", "p", "section", "aside", "footer", "table", "dl"};
            if (std::ranges::find(block_tags, item.tag) == block_tags.end()) continue;
            const bool link_row = item.stats.links >= 3 && item.stats.text <= 500 &&
                item.stats.link_text * 100 >= item.stats.text * 80 && item.stats.link_text / item.stats.links <= 30 &&
                !edgeContentDescendant(item.node);
            const bool copyright = item.start > content_end && item.stats.text <= 200 && item.stats.links <= 6 &&
                (lower(nodeText(item.node)).find("all rights reserved") != std::string::npos ||
                 nodeText(item.node).find("Â©") != std::string::npos || lower(nodeText(item.node)).find("(c) 20") != std::string::npos);
            if (link_row || copyright) blocked.insert(item.node);
        }
    }

    EdgeTextStats measure(lxb_dom_node_t* node, const bool in_link, std::size_t& counter, std::vector<EdgeMeasured>& output) {
        EdgeTextStats stats;
        if (node == nullptr) return stats;
        bool previous_was_heading = false;
        for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
            if (child->type == LXB_DOM_NODE_TYPE_TEXT) {
                auto* text = reinterpret_cast<lxb_dom_text_t*>(child);
                const std::size_t length = nonWhitespaceLength(bytesView(text->char_data.data.data, text->char_data.data.length));
                stats.text += length;
                if (in_link) stats.link_text += length;
                continue;
            }
            if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
            const std::string tag = elementName(child);
            if (tag == "script" || tag == "style" || tag == "noscript" || tag == "template" || hiddenElement(child)) continue;
            const bool is_link = tag == "a";
            ++counter;
            const std::size_t start = counter;
            const EdgeTextStats inner = measure(child, in_link || is_link, counter, output);
            ++counter;
            stats.text += inner.text;
            stats.link_text += inner.link_text;
            stats.links += inner.links + (is_link ? 1 : 0);
            const bool is_heading = tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6';
            output.push_back(EdgeMeasured{child, start, counter, inner, tag, previous_was_heading});
            previous_was_heading = is_heading;
        }
        return stats;
    }
};

bool hasStrongRepeatedContent(lxb_dom_node_t* node, const bool keep_comments, const bool strict_negative) {
    if (node == nullptr) return false;
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return false;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        const std::string tag = elementName(node);
        if (containerTag(tag)) {
            std::unordered_map<std::string, std::size_t> groups;
            for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
                if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
                const std::string child_tag = elementName(child);
                if (skippedTag(child_tag) || hiddenElement(child) || boilerplateNode(child, keep_comments, strict_negative)) continue;
                const std::string child_text = normalizedWhitespace(nodeText(child));
                if (child_text.size() < 8 || child_text.size() > 1200) continue;
                ++groups[child_tag + "|" + attribute(child, "class")];
            }
            for (const auto& [key, count] : groups) {
                if (count >= 3) return true;
            }
        }
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
        if (hasStrongRepeatedContent(child, keep_comments, strict_negative)) return true;
    }
    return false;
}

struct Renderer {
    std::string base_url;
    bool keep_comments = false;
    bool strict_negative = false;
    const EdgeBlockAnalysis* edge_blocks = nullptr;
    bool permit_link_blocks = false;
    bool strict_link_blocks = false;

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
        if (skippedTag(tag) || badFormNode(node) || hiddenElement(node) || boilerplateNode(node, keep_comments, strict_negative)) return;
        if (tag == "br") {
            output.push_back(explicit_line_break);
            return;
        }
        if (tag == "img") return;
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
        const bool block_boundary = tag == "div" || tag == "section" || tag == "article" || tag == "p" || tag == "li" ||
            tag == "tr" || tag == "td" || tag == "th" || (tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6');
        if (block_boundary) output.push_back(explicit_line_break);
        for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) appendInline(child, output, in_link);
        if (block_boundary) output.push_back(explicit_line_break);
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

    static std::size_t directTextLength(lxb_dom_node_t* node) {
        std::size_t length = 0;
        for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
            if (child->type != LXB_DOM_NODE_TYPE_TEXT) continue;
            auto* text = reinterpret_cast<lxb_dom_text_t*>(child);
            length += normalizedWhitespace(bytesView(text->char_data.data.data, text->char_data.data.length)).size();
        }
        return length;
    }

    static bool directTextDominated(lxb_dom_node_t* node) {
        const std::size_t direct = directTextLength(node);
        if (direct < 45) return false;
        const std::size_t total = normalizedWhitespace(nodeText(node)).size();
        return direct * 2 >= total;
    }

    static bool meaningfulBlockDescendant(lxb_dom_node_t* node) {
        for (lxb_dom_node_t* child = node == nullptr ? nullptr : node->first_child; child != nullptr; child = child->next) {
            if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
            const std::string child_tag = elementName(child);
            if (contentTag(child_tag) || child_tag == "ul" || child_tag == "ol" || child_tag == "summary") return true;
            if (meaningfulBlockDescendant(child)) return true;
        }
        return false;
    }

    static bool leafContentBlock(lxb_dom_node_t* node) {
        if (normalizedWhitespace(nodeText(node)).size() < 30) return false;
        return !meaningfulBlockDescendant(node);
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
        if (skippedTag(tag) || badFormNode(node) || hiddenElement(node)) return;
        if (edge_blocks != nullptr && edge_blocks->blocked.contains(node)) return;
        if (boilerplateNode(node, keep_comments, strict_negative)) return;
        if ((tag == "div" || tag == "section" || tag == "ul" || tag == "ol" || tag == "table" || tag == "tbody" || tag == "tr")) {
            const std::size_t total_text = visibleTextLength(node);
            if (total_text >= 40) {
                const std::size_t non_link = visibleNonLinkText(node);
                if (non_link < 100 && non_link * 4 < total_text) {
                    const std::string own_key = tag + "|" + attribute(node, "class");
                    std::size_t similar = 0;
                    std::unordered_map<std::string, std::size_t> child_groups;
                    for (lxb_dom_node_t* sib = node->parent == nullptr ? nullptr : node->parent->first_child; sib != nullptr; sib = sib->next) {
                        if (sib == node || sib->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
                        if (elementName(sib) + "|" + attribute(sib, "class") == own_key) ++similar;
                    }
                    bool repeated_children = false;
                    if (node->parent != nullptr && node->parent->first_child == node && node->parent->last_child == node) repeated_children = false;
                    std::unordered_map<std::string, std::size_t> groups;
                    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
                        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
                        ++groups[elementName(child) + "|" + attribute(child, "class")];
                    }
                    for (const auto& [key, count] : groups) {
                        if (count >= 3) repeated_children = true;
                    }
                    bool menu_like = false;
                    {
                        std::size_t anchor_count = 0, anchor_total = 0;
                        std::vector<lxb_dom_node_t*> stack{node};
                        while (!stack.empty()) {
                            lxb_dom_node_t* cur = stack.back();
                            stack.pop_back();
                            if (cur->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
                            if (elementName(cur) == "a" && cur != node) {
                                ++anchor_count;
                                anchor_total += visibleTextLength(cur);
                            }
                            for (lxb_dom_node_t* c = cur->first_child; c != nullptr; c = c->next) stack.push_back(c);
                        }
                        if (anchor_count >= 10) {
                            const double mean_len = static_cast<double>(anchor_total) / static_cast<double>(anchor_count);
                            if (mean_len < 20.0 && non_link * 8 < total_text) menu_like = true;
                        }
                    }
                    if (menu_like) return;
                    if (!permit_link_blocks && (strict_link_blocks || (similar < 2 && !repeated_children))) return;
                }
            }
        }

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
        if ((tag == "div" || tag == "section" || tag == "td" || tag == "article" || tag == "a") &&
            (directTextDominated(node) || leafContentBlock(node))) {
            const std::string text = inlineText(node);
            if (text.size() >= 30) {
                appendBlock(output, text);
                return;
            }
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

std::string trimTrailingLinkNoise(const std::string& content) {
    const std::string sep = std::string(1, char(10)) + std::string(1, char(10));
    std::vector<std::pair<std::size_t, std::size_t>> blocks;
    std::size_t position = 0;
    while (position < content.size()) {
        const std::size_t end = content.find(sep, position);
        blocks.emplace_back(position, end == std::string::npos ? content.size() : end);
        if (end == std::string::npos) break;
        position = end + sep.size();
    }
    std::size_t last_prose = blocks.size();
    for (std::size_t index = blocks.size(); index-- > 0;) {
        const std::string block = content.substr(blocks[index].first, blocks[index].second - blocks[index].first);
        std::string plain;
        bool in_link = false;
        for (std::size_t i = 0; i < block.size(); ++i) {
            if (block[i] == '[') in_link = true;
            else if (block[i] == ']') in_link = false;
            else if (!in_link && block[i] != '(' && !std::isspace(static_cast<unsigned char>(block[i]))) plain.push_back(block[i]);
        }
        if (plain.size() >= 100) { last_prose = index; break; }
        if (index == 0) { last_prose = blocks.size(); break; }
    }
    if (last_prose >= blocks.size()) return content;
    const std::size_t keep_blocks = std::min(blocks.size(), last_prose + 2);
    if (keep_blocks >= blocks.size()) return content;
    return content.substr(0, blocks[keep_blocks - 1].second);
}

std::size_t plainTextSize(const std::string& block) {
    std::size_t count = 0;
    bool in_link = false;
    for (std::size_t i = 0; i < block.size(); ++i) {
        if (block[i] == '[') in_link = true;
        else if (block[i] == ']') in_link = false;
        else if (!in_link && block[i] != '(' && !std::isspace(static_cast<unsigned char>(block[i]))) ++count;
    }
    return count;
}

std::string trimLeadingLinkNoise(const std::string& content) {
    const std::string sep = std::string(1, char(10)) + std::string(1, char(10));
    std::vector<std::pair<std::size_t, std::size_t>> blocks;
    std::size_t position = 0;
    while (position < content.size()) {
        const std::size_t end = content.find(sep, position);
        blocks.emplace_back(position, end == std::string::npos ? content.size() : end);
        if (end == std::string::npos) break;
        position = end + sep.size();
    }
    std::size_t first_prose = blocks.size();
    for (std::size_t index = 0; index < blocks.size(); ++index) {
        const std::string block = content.substr(blocks[index].first, blocks[index].second - blocks[index].first);
        if (plainTextSize(block) >= 100) { first_prose = index; break; }
    }
    if (first_prose == 0 || first_prose >= blocks.size()) return content;
    std::string output;
    for (std::size_t index = 0; index < first_prose; ++index) {
        const std::string block = content.substr(blocks[index].first, blocks[index].second - blocks[index].first);
        std::size_t total = 0;
        for (const char c : block) {
            if (!std::isspace(static_cast<unsigned char>(c))) ++total;
        }
        const bool link_dominated = total >= 20 && plainTextSize(block) * 3 < total;
        if (!link_dominated) {
            output.append(block);
            output.append(sep);
        }
    }
    output.append(content.substr(blocks[first_prose].first));
    return output;
}

std::string deduplicateBlocks(const std::string& content) {
    std::string output;
    std::unordered_set<std::string> seen;
    std::size_t position = 0;
    while (position < content.size()) {
        const std::size_t end = content.find("\n\n", position);
        const std::string block = content.substr(position, end == std::string::npos ? end : end - position);
        const std::string key = lower(normalizedWhitespace(block));
        bool bare_url_line = false;
        {
            const std::string trimmed_line = [&](){ std::string t; for (const char c : block) { if (c == char(10)) break; t.push_back(c);} return t; }();
            static const std::regex url_line_re(R"(^\s*[-*]?\s*(?:\*\*)?\[?https?://[^\s\]]+\]?[^\s]*\s*$)");
            if (block.size() < 400 && std::regex_search(trimmed_line, url_line_re)) bare_url_line = true;
        }
        bool truncated_teaser = false;
        {
            if (block.size() >= 60 && (block[0] == '-' || block[0] == '*')) {
                std::size_t lines = 0, ellipsis = 0;
                std::size_t start = 0;
                for (std::size_t i = 0; i <= block.size(); ++i) {
                    if (i == block.size() || block[i] == char(10)) {
                        if (i > start + 3) {
                            ++lines;
                            std::size_t e = i;
                            while (e > start && std::isspace(static_cast<unsigned char>(block[e-1]))) --e;
                            if (e >= start + 3 && block[e-1] == '.' && block[e-2] == '.' && block[e-3] == '.') ++ellipsis;
                        }
                        start = i + 1;
                    }
                }
                if (lines >= 1 && ellipsis * 2 >= lines) truncated_teaser = true;
            }
        }
        bool share_intent = key.find("twitter.com/intent") != std::string::npos || key.find("facebook.com/sharer") != std::string::npos ||
            key.find("linkedin.com/share") != std::string::npos || key.find("share?text=") != std::string::npos ||
            key.find("api.whatsapp.com/send") != std::string::npos || key.find("t.me/share") != std::string::npos;
        bool date_byline = false;
        {
            static const std::regex dateline_re(R"(^(published|posted|updated|written)(\s+(on|by|in|at))?\s+.{0,60}(19|20)\d\d)", std::regex::icase);
            if (key.size() < 130 && std::regex_search(key, dateline_re)) date_byline = true;
        }
        bool bare_media_url = false;
        if (key.find(' ') == std::string::npos && key.size() > 25 &&
            (key.find("http") == 0 || key.find("www.") == 0)) {
            static constexpr std::array img_exts{".jpg", ".jpeg", ".png", ".gif", ".webp", ".svg", ".mp4", ".avif"};
            bare_media_url = std::ranges::any_of(img_exts, [&key](const std::string_view ext) { return key.find(ext) != std::string::npos; });
        }
        if (!truncated_teaser && !bare_media_url && !bare_url_line && !share_intent && !date_byline && (key.size() < 25 || seen.insert(key).second)) {
            if (!output.empty() && !block.empty()) output += "\n\n";
            output += block;
        }
        if (end == std::string::npos) break;
        position = end + 2;
    }
    return output;
}

std::string dedupeAdjacentLinks(std::string content) {
    static const std::regex dup_link(R"((\[[^\]]+\]\([^)]+\))\1)");
    while (std::regex_search(content, dup_link)) {
        content = std::regex_replace(content, dup_link, "$1", std::regex_constants::format_first_only);
    }
    return content;
}

std::string stripShortcodes(std::string content) {
    static const std::regex shortcode(R"(\[/?(?:vc|et|fusion|mk|ux|qode|avada|ct|reusable|wps|salient)[A-Za-z0-9_\-]*(?:\s+[^\]\n]*)?\])");
    content = std::regex_replace(content, shortcode, " ");
    static const std::regex excess_blank_lines(R"(\n{3,})");
    return std::regex_replace(content, excess_blank_lines, "\n\n");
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

void metaContents(lxb_dom_node_t* node, const std::string_view wanted, std::vector<std::string>& values) {
    if (node == nullptr) return;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && elementName(node) == "meta") {
        const std::string key = lower(attribute(node, "name").empty() ? attribute(node, "property") : attribute(node, "name"));
        const std::string content = normalizedWhitespace(attribute(node, "content"));
        if (key == wanted && !content.empty()) values.push_back(content);
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) metaContents(child, wanted, values);
}

std::string joinedMetaContent(lxb_dom_node_t* node, const std::string_view wanted) {
    std::vector<std::string> values;
    metaContents(node, wanted, values);
    if (values.empty()) return {};
    if (values.size() == 1) return values.front();
    std::string joined;
    for (const std::string& value : values) {
        if (!joined.empty()) joined += "; ";
        joined += value;
    }
    return joined;
}


std::size_t visibleTextLength(lxb_dom_node_t* node) {
    if (node == nullptr) return 0;
    if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
        auto* text = reinterpret_cast<lxb_dom_text_t*>(node);
        return normalizedWhitespace(bytesView(text->char_data.data.data, text->char_data.data.length)).size();
    }
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->type != LXB_DOM_NODE_TYPE_DOCUMENT) return 0;
    const std::string tag = elementName(node);
    if (tag == "script" || tag == "style" || tag == "noscript" || tag == "template" || tag == "svg" || hiddenElement(node)) return 0;
    std::size_t total = 0;
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) total += visibleTextLength(child);
    return total;
}

lxb_dom_node_t* findSemanticMain(lxb_dom_node_t* node) {
    if (node == nullptr) return nullptr;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        const std::string tag = elementName(node);
        if (tag == "main" || attribute(node, "role") == "main") return node;
    }
    for (lxb_dom_node_t* child = node->first_child; child != nullptr; child = child->next) {
        if (lxb_dom_node_t* found = findSemanticMain(child)) return found;
    }
    return nullptr;
}

struct HtmlExtraction {
    std::string content;
    std::string title;
    std::string description;
    std::string author;
    std::string keywords;
    std::string journal;
    std::string published;
    std::string doi;
};

HtmlExtraction extractHtmlContent(const std::string& html, const std::string& base_url) {
    HtmlExtraction extracted;
    HtmlDocumentPtr document(lxb_html_document_create());
    if (!document) return extracted;
    if (lxb_html_document_parse(document.get(), reinterpret_cast<const lxb_char_t*>(html.data()), html.size()) != LXB_STATUS_OK) {
        return extracted;
    }
    lxb_dom_node_t* document_node = reinterpret_cast<lxb_dom_node_t*>(document.get());
    std::size_t title_length = 0;
    const lxb_char_t* raw_title = lxb_html_document_title(document.get(), &title_length);
    extracted.title = normalizedWhitespace(bytesView(raw_title, title_length));
    const std::string citation_title = normalizedWhitespace(firstMetaContent(document_node, "citation_title"));
    if (!citation_title.empty()) extracted.title = citation_title;
    extracted.description = normalizedWhitespace(firstMetaContent(document_node, "description"));
    if (extracted.description.empty()) extracted.description = normalizedWhitespace(firstMetaContent(document_node, "og:description"));
    extracted.author = joinedMetaContent(document_node, "citation_author");
    if (extracted.author.empty()) extracted.author = normalizedWhitespace(firstMetaContent(document_node, "author"));
    if (extracted.author.empty()) extracted.author = normalizedWhitespace(firstMetaContent(document_node, "article:author"));
    extracted.journal = normalizedWhitespace(firstMetaContent(document_node, "citation_journal_title"));
    extracted.published = normalizedWhitespace(firstMetaContent(document_node, "citation_publication_date"));
    if (extracted.published.empty()) extracted.published = normalizedWhitespace(firstMetaContent(document_node, "citation_online_date"));
    extracted.doi = normalizedWhitespace(firstMetaContent(document_node, "citation_doi"));
    extracted.keywords = joinedMetaContent(document_node, "citation_keywords");
    if (extracted.keywords.empty()) extracted.keywords = joinedMetaContent(document_node, "keywords");
    if (extracted.keywords.empty()) extracted.keywords = joinedMetaContent(document_node, "dc.subject");

    const std::string url_lower = lower(base_url);
    const std::string html_lower = lower(html.substr(0, std::min<std::size_t>(html.size(), 300000)));
    const auto occurrences = [&html_lower](const std::string_view needle) {
        std::size_t count = 0;
        std::size_t position = 0;
        while ((position = html_lower.find(needle, position)) != std::string::npos) {
            ++count;
            position += needle.size();
        }
        return count;
    };
    const std::size_t repeated_posts = occurrences("ipscomment") + occurrences("cpost") + occurrences("postitem") +
        occurrences("posttext") +
        occurrences("message-body") + occurrences("bbwrapper");
    const bool forum_like = repeated_posts >= 4 || url_lower.find("forum") != std::string::npos ||
        url_lower.find("/topic") != std::string::npos || url_lower.find("/threads/") != std::string::npos ||
        url_lower.find("/questions/") != std::string::npos || url_lower.find("/t/") != std::string::npos;
    const bool article_like = html_lower.find("entry-content") != std::string::npos ||
        html_lower.find("type-post") != std::string::npos || html_lower.find("hentry") != std::string::npos;
    const bool keep_forum_comments = forum_like && !article_like;

    std::vector<lxb_dom_node_t*> forum_posts;
    collectForumPostContent(document_node, forum_posts);
    const bool structured_forum = forum_like && forum_posts.size() >= 2;
    const bool effective_keep_comments = keep_forum_comments || structured_forum;
    EdgeBlockAnalysis edge_blocks(document_node);
    const auto render_content = [&](const bool strict_negative) {
        bool forced_single_article = false;
        lxb_dom_node_t* root = chooseContentRoot(document.get(), effective_keep_comments, strict_negative, &forced_single_article);
        bool listing_like = hasStrongRepeatedContent(document_node, effective_keep_comments, strict_negative);
        if (listing_like) {
            std::vector<lxb_dom_node_t*> arts;
            collectSubstantialArticles(document_node, arts);
            if (!arts.empty() && visibleNonLinkText(document_node) > 0 && visibleNonLinkText(arts.front()) * 2 >= visibleNonLinkText(document_node)) listing_like = false;
        }
        Renderer renderer{.base_url = base_url, .keep_comments = effective_keep_comments, .strict_negative = strict_negative,
                          .edge_blocks = &edge_blocks, .permit_link_blocks = listing_like && !forced_single_article,
                          .strict_link_blocks = false};
        std::string content;
        if (structured_forum) {
            for (lxb_dom_node_t* post : forum_posts) renderer.renderBlock(post, content);
        } else {
            renderer.renderChildren(root, content);
        }
        if (content.size() < 200 && visibleTextLength(document_node) >= 2000 && !renderer.permit_link_blocks) {
            renderer.permit_link_blocks = true;
            std::string retry;
            renderer.renderChildren(root, retry);
            if (retry.size() > content.size()) content = std::move(retry);
        }

        lxb_dom_node_t* semantic_main = findSemanticMain(document_node);
        lxb_dom_node_t* fallback_root = semantic_main != nullptr ? semantic_main : reinterpret_cast<lxb_dom_node_t*>(lxb_html_document_body_element(document.get()));
        const std::size_t fallback_visible = visibleTextLength(fallback_root);
        if (!forced_single_article && fallback_root != nullptr && fallback_root != root && fallback_visible >= 800 && content.size() * 3 < fallback_visible) {
            std::string fallback_content;
            renderer.renderChildren(fallback_root, fallback_content);
            if (fallback_content.size() > content.size()) content = std::move(fallback_content);
        }
        std::vector<lxb_dom_node_t*> semantic_headers;
        collectSemanticHeaders(document_node, root, semantic_headers);
        if (!semantic_headers.empty()) {
            std::string extra;
            for (lxb_dom_node_t* header_node : semantic_headers) {
                const std::string probe = normalizedWhitespace(nodeText(header_node)).substr(0, 60);
                if (probe.size() >= 40 && lower(normalizedWhitespace(content)).find(lower(probe)) != std::string::npos) continue;
                renderer.renderBlock(header_node, extra);
            }
            if (!extra.empty()) content = std::move(extra) + "\n\n" + content;
        }
        std::string rendered = deduplicateBlocks(dedupeAdjacentLinks(stripShortcodes(std::move(content))));
        if (!listing_like) rendered = trimLeadingLinkNoise(rendered);
        return trimTrailingLinkNoise(std::move(rendered));
    };
    const std::string strict_content = render_content(true);
    extracted.content = render_content(false);
    if (strict_content.size() >= 400 || strict_content.size() * 2 >= extracted.content.size()) extracted.content = strict_content;
    if (extracted.content.size() < 240) {
        std::string json_body;
        findJsonLd(document_node, json_body);
        if (json_body.size() > extracted.content.size()) extracted.content = normalizedWhitespace(json_body);
    }
    return extracted;
}

std::string browserExecutable() {
    std::vector<std::string> candidates;
#ifdef _WIN32
    candidates = {
        R"(C:\Program Files\Google\Chrome\Application\chrome.exe)",
        R"(C:\Program Files (x86)\Google\Chrome\Application\chrome.exe)",
        R"(C:\Program Files\Microsoft\Edge\Application\msedge.exe)",
        R"(C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe)",
    };
    const auto add_env_candidates = [&candidates](const char* variable) {
        const char* root = std::getenv(variable);
        if (root == nullptr) return;
        candidates.push_back(std::string(root) + R"(\Google\Chrome\Application\chrome.exe)");
        candidates.push_back(std::string(root) + R"(\Microsoft\Edge\Application\msedge.exe)");
    };
    add_env_candidates("ProgramFiles");
    add_env_candidates("PROGRAMFILES");
    add_env_candidates("ProgramFiles(x86)");
    add_env_candidates("LOCALAPPDATA");
#else
    candidates = {"google-chrome", "chrome", "chromium", "chromium-browser", "microsoft-edge"};
#endif
    for (const std::string& candidate : candidates) {
#ifdef _WIN32
        if (std::filesystem::exists(candidate)) return candidate;
#else
        return candidate;
#endif
    }
    return {};
}

std::string browserFetchUrl(const std::string& url) {
    const std::size_t scheme_end = url.find("://");
    const std::size_t host_begin = scheme_end == std::string::npos ? 0 : scheme_end + 3;
    const std::size_t host_end = url.find('/', host_begin);
    const std::string host = lower(url.substr(host_begin, host_end == std::string::npos ? host_end : host_end - host_begin));
    if (host != "oac.cdlib.org" && host != "www.oac.cdlib.org") return url;
    const std::size_t ark_begin = url.find("/findaid/ark:");
    if (ark_begin == std::string::npos) return url;
    if (url.find("/entire_text", ark_begin) == std::string::npos) return url;
    const std::size_t ark_start = ark_begin + 9;
    const std::size_t first_slash = url.find('/', ark_start);
    if (first_slash == std::string::npos) return url;
    const std::size_t second_slash = url.find('/', first_slash + 1);
    if (second_slash == std::string::npos) return url;
    const std::size_t ark_end = url.find('/', second_slash + 1);
    const std::string ark = url.substr(ark_start, ark_end == std::string::npos ? ark_end : ark_end - ark_start);
    const std::string origin = host_end == std::string::npos ? url : url.substr(0, host_end);
    return origin + "/findaid/static/" + ark;
}

std::string percentEncode(std::string_view input);

#ifndef MICROCODEX_NO_CDP
int cdpPort() { return 9333; }

std::string cdpHttp(const std::string& method, const std::string& path, const std::stop_token stop_token) {
    static const std::vector<std::string> no_headers;
    auto response = performHttpRequest({.method = method == "PUT" || method == "POST" ? HttpMethod::Post : HttpMethod::Get,
                                        .url = "http://127.0.0.1:" + std::to_string(cdpPort()) + path,
                                        .headers = no_headers,
                                        .body = {},
                                        .idle_timeout_seconds = 3,
                                        .total_timeout_seconds = 5,
                                        .maximum_response_bytes = 1 << 20,
                                        .stop_token = stop_token,
                                        .redirect_limit = 0,
                                        .user_agent = "microcodex-cdp"});
    if (!response || response->status < 200 || response->status >= 300) return {};
    return response->body;
}

bool ensureCdpBrowser(const std::stop_token stop_token) {
    if (!cdpHttp("GET", "/json/version", stop_token).empty()) return true;
    const std::string executable = browserExecutable();
    if (executable.empty()) return false;
#ifdef _WIN32
    const std::string profile = (std::filesystem::temp_directory_path() / "microcodex-cdp-profile").string();
    std::error_code ec;
    std::filesystem::create_directories(profile, ec);
    std::string command = "\"" + executable + "\" --headless=new --disable-gpu --disable-extensions --no-first-run"
        " --disable-background-networking --mute-audio --remote-debugging-port=" + std::to_string(cdpPort()) +
        " --user-data-dir=\"" + profile + "\" about:blank";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process_info{};
    if (CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &startup, &process_info) == 0) {
        return false;
    }
    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);
#else
    const std::string command = "\"" + executable + "\" --headless=new --disable-gpu --no-first-run"
        " --remote-debugging-port=" + std::to_string(cdpPort()) + " --user-data-dir=/tmp/microcodex-cdp-profile about:blank >/dev/null 2>&1 &";
    if (std::system(command.c_str()) != 0) return false;
#endif
    for (int attempt = 0; attempt < 30; ++attempt) {
        if (!cdpHttp("GET", "/json/version", stop_token).empty()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return false;
}

bool cdpWsSend(CURL* curl, const std::string& payload) {
    std::size_t sent = 0;
    const CURLcode code = curl_ws_send(curl, payload.data(), payload.size(), &sent, 0, CURLWS_TEXT);
    return code == CURLE_OK && sent == payload.size();
}

std::string cdpWsRecvMessage(CURL* curl, const std::stop_token stop_token, const int timeout_ms = 8000) {
    std::string message;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline && !stop_token.stop_requested()) {
        char buffer[65536];
        std::size_t received = 0;
        const curl_ws_frame* frame = nullptr;
        const CURLcode code = curl_ws_recv(curl, buffer, sizeof(buffer), &received, &frame);
        if (code == CURLE_AGAIN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (code != CURLE_OK) return {};
        if (received > 0) message.append(buffer, received);
        if (frame != nullptr && frame->bytesleft == 0 && !message.empty()) return message;
    }
    return message.empty() ? std::string{} : message;
}

std::string cdpEvaluate(CURL* curl, const std::string& expression, const std::stop_token stop_token, int& next_id) {
    std::string escaped;
    for (const char c : expression) {
        if (c == '"' || c == '\\') escaped += '\\';
        if (c == '\n') {
            escaped += "\\n";
        } else {
            escaped += c;
        }
    }
    const int id = next_id++;
    const std::string payload = "{\"id\":" + std::to_string(id) +
        ",\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"" + escaped + "\",\"returnByValue\":true}}";
    if (!cdpWsSend(curl, payload)) return {};
    for (int reads = 0; reads < 20; ++reads) {
        const std::string message = cdpWsRecvMessage(curl, stop_token);
        if (message.empty()) return {};
        if (message.find("\"id\":" + std::to_string(id)) == std::string::npos) continue;
        auto result = json::findJsonMember(message, "result");
        if (!result || !*result) return {};
        auto value = json::jsonStringMember(**result, "value");
        if (!value || !*value) return {};
        return **value;
    }
    return {};
}

std::string renderWithCdpBrowser(const std::string& url, const std::stop_token stop_token) {
    if (!ensureCdpBrowser(stop_token)) return {};
    const std::string created = cdpHttp("PUT", "/json/new?" + percentEncode(url), stop_token);
    if (created.empty()) return {};
    auto ws_url_exp = json::jsonStringMember(created, "webSocketDebuggerUrl");
    auto target_id_exp = json::jsonStringMember(created, "id");
    if (!ws_url_exp || !*ws_url_exp || !target_id_exp || !*target_id_exp) return {};
    const std::string ws_url = **ws_url_exp;
    const std::string target_id = **target_id_exp;

    CURL* curl = curl_easy_init();
    if (curl == nullptr) return {};
    curl_easy_setopt(curl, CURLOPT_URL, ws_url.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    std::string output;
    const CURLcode connect_code = curl_easy_perform(curl);
    if (connect_code == CURLE_OK) {
        int next_id = 1;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(9);
        std::string last_state;
        int stable_count = 0;
        while (std::chrono::steady_clock::now() < deadline && !stop_token.stop_requested()) {
            const std::string state = cdpEvaluate(curl, "document.readyState+\"|\"+(document.body?document.body.innerText.length:0)", stop_token, next_id);
            if (!state.empty() && state == last_state && state.find("complete") != std::string::npos) {
                if (++stable_count >= 1) break;
            } else {
                stable_count = 0;
            }
            if (!state.empty()) last_state = state;
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
        }
        output = cdpEvaluate(curl, "document.documentElement.outerHTML", stop_token, next_id);
    }
    curl_easy_cleanup(curl);
    cdpHttp("GET", "/json/close/" + target_id, stop_token);
    if (output.size() < 500) return {};
    if (output.find("<html") == std::string::npos && output.find("<!DOCTYPE") == std::string::npos && output.find("<body") == std::string::npos) return {};
    if (output.size() > maximum_fetch_bytes) output.resize(maximum_fetch_bytes);
    return output;
}
#endif

std::string renderWithBrowser(const std::string& url, const std::stop_token stop_token) {
#ifdef MICROCODEX_NO_CDP
    return {};
#else
    if (std::string rendered = renderWithCdpBrowser(url, stop_token); !rendered.empty()) return rendered;
    const std::string executable = browserExecutable();
    if (executable.empty()) return {};
    const std::filesystem::path profile = std::filesystem::temp_directory_path() /
                                          ("microcodex-webfetch-" + std::to_string(std::hash<std::string>{}(
                                               url + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))));
    std::error_code error;
    std::filesystem::create_directories(profile, error);
    const std::vector<std::string> arguments{
        executable,
        "--headless=new",
        "--disable-gpu",
        "--disable-extensions",
        "--disable-background-networking",
        "--no-first-run",
        "--user-data-dir=" + profile.string(),
        "--virtual-time-budget=12000",
        "--dump-dom",
        browserFetchUrl(url),
    };
    auto result = runProgramWithTimeout(arguments, "MICROCODEX_WEBFETCH_BROWSER=1", stop_token, std::chrono::seconds(20));
    std::filesystem::remove_all(profile, error);
    if (!result || result->error_code != 0 || result->output.size() < 500) return {};
    if (result->output.find("<html") == std::string::npos && result->output.find("<!DOCTYPE") == std::string::npos) return {};
    if (result->output.size() > maximum_fetch_bytes) result->output.resize(maximum_fetch_bytes);
    return result->output;
#endif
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

    std::vector<std::string> lowercase_blocks;
    lowercase_blocks.reserve(blocks.size());
    for (const std::string& block : blocks) lowercase_blocks.push_back(lower(block));
    std::vector<std::size_t> term_occurrences(terms.size(), 0);
    for (std::size_t term_index = 0; term_index < terms.size(); ++term_index) {
        for (const std::string& block : lowercase_blocks) {
            if (block.find(terms[term_index]) != std::string::npos) ++term_occurrences[term_index];
        }
    }
    const auto term_weight = [&blocks](const std::size_t occurrences) {
        return 1.0 + std::log((static_cast<double>(blocks.size()) + 1.0) / (static_cast<double>(occurrences) + 1.0));
    };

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

    struct RankedSection {
        std::string output;
        double score = 0.0;
        std::size_t original_index = 0;
    };
    std::vector<RankedSection> ranked_sections;
    std::string lead_output;

    for (std::size_t section_index = 0; section_index < sections.size(); ++section_index) {
        const std::vector<std::string>& section = sections[section_index];
        const bool has_heading = !section.empty() && is_heading(section.front());
        const std::string& heading = has_heading ? section.front() : blocks.front();
        double score = 0.0;
        for (const std::string& block : section) {
            const std::string lowercase = lower(block);
            std::vector<bool> matched(terms.size(), false);
            const auto weighted_term = [&terms, &term_weight, &term_occurrences](const std::size_t term_index) {
                const double denominator = terms.size() <= 1 ? 1.0 : static_cast<double>(terms.size() - 1);
                const double position = static_cast<double>(term_index) / denominator;
                const double positional = 1.0 + 12.0 * position * position * position;
                return term_weight(term_occurrences[term_index]) * positional;
            };
            for (std::size_t term_index = 0; term_index < terms.size(); ++term_index) {
                if (lowercase.find(terms[term_index]) == std::string::npos) continue;
                matched[term_index] = true;
                score += weighted_term(term_index);
            }
            // Adjacent surviving query terms often represent a phrase. Reward their
            // co-occurrence strongly so rare multi-term evidence outranks pages
            // that merely repeat common clue words.
            for (std::size_t term_index = 0; term_index + 1 < terms.size(); ++term_index) {
                if (matched[term_index] && matched[term_index + 1]) {
                    score += weighted_term(term_index) * weighted_term(term_index + 1);
                }
            }
        }

        std::string output;
        std::size_t section_characters = 0;
        for (const std::string& block : section) section_characters += block.size();
        const bool compact_section = section.size() <= 18 && section_characters <= 5000;
        if ((has_heading && matches_query(heading)) || (compact_section && score > 0.0)) {
            for (const std::string& block : section) Renderer::appendBlock(output, block);
        } else {
            std::vector<bool> included(section.size(), false);
            const std::size_t first_content = has_heading ? 1 : 0;
            if (section_index == 0 && !has_heading && !section.empty()) included[0] = true;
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
                    Renderer::appendBlock(output, heading);
                    heading_emitted = true;
                }
                Renderer::appendBlock(output, section[index]);
            }
        }
        if (output.empty()) continue;
        if (section_index == 0 && !has_heading) {
            lead_output = output;
        } else {
            ranked_sections.push_back({std::move(output), score, section_index});
        }
    }
    std::ranges::stable_sort(ranked_sections, [](const RankedSection& left, const RankedSection& right) {
        if (left.score != right.score) return left.score > right.score;
        return left.original_index < right.original_index;
    });

    std::string filtered = lead_output;
    for (const RankedSection& section : ranked_sections) filtered += section.output;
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

std::string percentEncode(const std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    for (const char raw_character : value) {
        const auto character = static_cast<unsigned char>(raw_character);
        const bool safe = std::isalnum(character) != 0 || character == '-' || character == '_' || character == '.' || character == '~';
        if (safe) {
            output.push_back(static_cast<char>(character));
        } else {
            output.push_back('%');
            output.push_back(hex[character >> 4U]);
            output.push_back(hex[character & 0x0fU]);
        }
    }
    return output;
}

std::string extractDoi(const std::string& url) {
    std::string lowercase = lower(url);
    std::size_t start = lowercase.find("10.");
    if (start == std::string::npos) return {};
    while (start != std::string::npos && (start + 4 >= url.size() || std::isdigit(static_cast<unsigned char>(url[start + 3])) == 0)) {
        start = lowercase.find("10.", start + 1);
    }
    if (start == std::string::npos) return {};
    std::size_t end = start;
    while (end < url.size()) {
        const unsigned char character = static_cast<unsigned char>(url[end]);
        if (std::isalnum(character) == 0 && character != '/' && character != '.' && character != '_' && character != '-' &&
            character != '(' && character != ')' && character != ';') {
            break;
        }
        ++end;
    }
    std::string doi = url.substr(start, end - start);
    while (!doi.empty() && (doi.back() == '.' || doi.back() == ')' || doi.back() == ';')) doi.pop_back();
    for (const std::string_view suffix : {"/html", "/pdf", "/epdf", "/full", "/abstract", "/meta"}) {
        if (doi.size() > suffix.size() && lower(std::string_view(doi).substr(doi.size() - suffix.size())) == suffix) {
            doi.resize(doi.size() - suffix.size());
        }
    }
    return doi;
}

std::string jsonStringValue(const std::string_view object, const std::string_view key) {
    auto member = json::findJsonMember(object, key);
    if (!member || !*member) return {};
    std::size_t position = 0;
    auto parsed = json::parseJsonString(**member, position);
    return parsed ? std::move(*parsed) : std::string{};
}

std::string firstJsonArrayString(const std::string_view object, const std::string_view key) {
    auto member = json::findJsonMember(object, key);
    if (!member || !*member) return {};
    auto elements = json::jsonArrayElements(**member);
    if (!elements || elements->empty()) return {};
    std::size_t position = 0;
    auto parsed = json::parseJsonString(elements->front(), position);
    return parsed ? std::move(*parsed) : std::string{};
}

void appendUtf8(std::string& output, unsigned long codepoint) {
    if (codepoint < 0x80) {
        output.push_back(static_cast<char>(codepoint));
    } else if (codepoint < 0x800) {
        output.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint < 0x10000) {
        output.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint <= 0x10ffff) {
        output.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
}

std::string decodeHtmlEntities(const std::string& input) {
    std::string output;
    output.reserve(input.size());
    for (std::size_t index = 0; index < input.size();) {
        if (input[index] != '&') {
            output.push_back(input[index++]);
            continue;
        }
        const std::size_t end = input.find(';', index + 1);
        if (end == std::string::npos || end - index > 12) {
            output.push_back(input[index++]);
            continue;
        }
        const std::string entity = input.substr(index + 1, end - index - 1);
        if (entity == "amp") output.push_back('&');
        else if (entity == "lt") output.push_back('<');
        else if (entity == "gt") output.push_back('>');
        else if (entity == "quot") output.push_back('"');
        else if (entity == "apos") output.push_back('\'');
        else if (entity == "nbsp") output.push_back(' ');
        else if (!entity.empty() && entity.front() == '#') {
            try {
                const unsigned long codepoint = entity.size() > 1 && (entity[1] == 'x' || entity[1] == 'X')
                                                    ? std::stoul(entity.substr(2), nullptr, 16)
                                                    : std::stoul(entity.substr(1), nullptr, 10);
                appendUtf8(output, codepoint);
            } catch (...) {
                output.append(input, index, end - index + 1);
            }
        } else {
            output.append(input, index, end - index + 1);
        }
        index = end + 1;
    }
    return output;
}

std::string stripMarkup(const std::string& input) {
    std::string output;
    output.reserve(input.size());
    bool in_tag = false;
    for (const char character : input) {
        if (character == '<') {
            in_tag = true;
            output.push_back(' ');
            continue;
        }
        if (character == '>' && in_tag) {
            in_tag = false;
            continue;
        }
        if (!in_tag) output.push_back(character);
    }
    return normalizedWhitespace(decodeHtmlEntities(output));
}

std::string fetchCrossrefMetadata(const std::string& doi, const std::stop_token stop_token) {
    if (doi.empty()) return {};
    const std::array<std::string, 1> headers{"Accept: application/json"};
    const std::string api_url = "https://api.crossref.org/works/" + percentEncode(doi);
    auto response = performHttpRequest({.method = HttpMethod::Get,
                                        .url = api_url,
                                        .headers = headers,
                                        .body = {},
                                        .idle_timeout_seconds = 5,
                                        .total_timeout_seconds = 8,
                                        .maximum_response_bytes = 1024 * 1024,
                                        .stop_token = stop_token,
                                        .redirect_limit = 3,
                                        .user_agent = browser_user_agent});
    if (!response || response->status != 200 || response->body.empty()) return {};
    auto message_member = json::findJsonMember(response->body, "message");
    if (!message_member || !*message_member) return {};
    const std::string_view message = **message_member;

    const std::string title = firstJsonArrayString(message, "title");
    const std::string journal = firstJsonArrayString(message, "container-title");
    const std::string abstract = stripMarkup(jsonStringValue(message, "abstract"));
    std::string authors;
    auto authors_member = json::findJsonMember(message, "author");
    if (authors_member && *authors_member) {
        auto elements = json::jsonArrayElements(**authors_member);
        if (elements) {
            for (const std::string_view author : *elements) {
                const std::string given = jsonStringValue(author, "given");
                const std::string family = jsonStringValue(author, "family");
                std::string name = normalizedWhitespace(given + " " + family);
                if (name.empty()) continue;
                if (!authors.empty()) authors += "; ";
                authors += name;
            }
        }
    }

    std::string output;
    if (!title.empty()) output += "Title: " + title + "\n";
    if (!authors.empty()) output += "Authors: " + authors + "\n";
    if (!journal.empty()) output += "Journal: " + journal + "\n";
    output += "DOI: " + doi + "\n";
    if (!abstract.empty()) output += "\nAbstract\n" + abstract + "\n";
    return output;
}

std::expected<std::string, std::string> fetchSimpleText(const std::string& url, const std::stop_token stop_token) {
    const std::array<std::string, 1> headers{"Accept: application/json,text/plain;q=0.8,*/*;q=0.5"};
    auto response = performHttpRequest({.method = HttpMethod::Get,
                                        .url = url,
                                        .headers = headers,
                                        .body = {},
                                        .idle_timeout_seconds = 5,
                                        .total_timeout_seconds = 8,
                                        .maximum_response_bytes = 1024 * 1024,
                                        .stop_token = stop_token,
                                        .redirect_limit = 3,
                                        .user_agent = browser_user_agent});
    if (!response) return std::unexpected(response.error().message);
    if (response->status < 200 || response->status >= 300 || response->body.empty()) return std::unexpected("metadata endpoint unavailable");
    return response->body;
}

std::vector<std::string> jsonStringValues(const std::string_view json, const std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\":";
    std::vector<std::string> values;
    std::size_t position = 0;
    while ((position = json.find(needle, position)) != std::string_view::npos) {
        position += needle.size();
        while (position < json.size() && std::isspace(static_cast<unsigned char>(json[position])) != 0) ++position;
        if (position < json.size() && json[position] == '"') {
            auto value = json::parseJsonString(json, position);
            if (value && !value->empty()) values.push_back(std::move(*value));
        }
    }
    return values;
}

std::string hostFromUrl(const std::string& url);

std::string fetchOpenAlexPdf(const std::string& doi, const std::string& origin_host, const std::stop_token stop_token) {
    if (doi.empty()) return {};
    const std::string api = "https://api.openalex.org/works/https://doi.org/" + percentEncode(doi);
    auto body = fetchSimpleText(api, stop_token);
    if (!body) return {};
    const std::vector<std::string> pdf_urls = jsonStringValues(*body, "pdf_url");
    const auto try_pdf = [&](const std::string& pdf_url) -> std::string {
        auto valid = validatedUrl(pdf_url);
        if (!valid) return {};
        const std::array<std::string, 1> headers{"Accept: application/pdf,*/*;q=0.5"};
        auto pdf = performHttpRequest({.method = HttpMethod::Get,
                                       .url = *valid,
                                       .headers = headers,
                                       .body = {},
                                       .idle_timeout_seconds = 6,
                                       .total_timeout_seconds = 12,
                                       .maximum_response_bytes = maximum_fetch_bytes,
                                       .stop_token = stop_token,
                                       .redirect_limit = 4,
                                       .user_agent = browser_user_agent});
        if (!pdf || pdf->status < 200 || pdf->status >= 300) return {};
        if (!pdf->body.starts_with("%PDF-") && pdf->content_type.find("pdf") == std::string::npos) return {};
        return extractPdfText(pdf->body);
    };
    for (const bool alternate_only : {true, false}) {
        for (const std::string& pdf_url : pdf_urls) {
            if (alternate_only && hostFromUrl(pdf_url) == origin_host) continue;
            std::string text = try_pdf(pdf_url);
            if (!text.empty()) return text;
        }
    }
    return {};
}

std::string hostFromUrl(const std::string& url) {
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return {};
    const std::size_t begin = scheme_end + 3;
    std::size_t end = url.find_first_of("/?", begin);
    std::string authority = url.substr(begin, end == std::string::npos ? end : end - begin);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t closing = authority.find(']');
        return lower(authority.substr(1, closing == std::string::npos ? closing : closing - 1));
    }
    return lower(authority.substr(0, authority.find(':')));
}

std::string lastUrlPathSegment(const std::string& url) {
    std::size_t end = url.find_first_of("?#");
    if (end == std::string::npos) end = url.size();
    std::size_t begin = end;
    while (begin > 0 && url[begin - 1] != '/') --begin;
    std::string segment = url.substr(begin, end - begin);
    if (segment.empty() && begin > 1) {
        --begin;
        end = begin;
        while (begin > 0 && url[begin - 1] != '/') --begin;
        segment = url.substr(begin, end - begin);
    }
    return segment;
}

std::string fetchWikitreeMetadata(const std::string& url, const std::stop_token stop_token) {
    const std::string host = hostFromUrl(url);
    if (host != "www.wikitree.com" && host != "wikitree.com") return {};
    const std::size_t wiki = url.find("/wiki/");
    if (wiki == std::string::npos) return {};
    std::size_t begin = wiki + 6;
    std::size_t end = url.find_first_of("/?#", begin);
    const std::string key = url.substr(begin, end == std::string::npos ? end : end - begin);
    if (key.empty()) return {};
    const std::string api = "https://api.wikitree.com/api.php?action=getProfile&key=" + percentEncode(key) +
                            "&fields=FirstName,MiddleName,LastNameAtBirth,LastNameCurrent,BirthDate,BirthLocation,DeathDate,DeathLocation,Bio&format=json";
    auto body = fetchSimpleText(api, stop_token);
    if (!body) return {};
    auto rows = json::jsonArrayElements(*body);
    if (!rows || rows->empty()) return {};
    auto profile_member = json::findJsonMember(rows->front(), "profile");
    if (!profile_member || !*profile_member) return {};
    const std::string_view profile = **profile_member;
    auto field = [&profile](const std::string_view name) { return jsonStringValue(profile, name); };
    const std::string first = field("FirstName");
    const std::string middle = field("MiddleName");
    const std::string birth_name = field("LastNameAtBirth");
    const std::string current_name = field("LastNameCurrent");
    std::string output;
    if (!birth_name.empty() && birth_name != current_name) {
        output += "Full name with birth and married surnames: " + normalizedWhitespace(first + " " + middle + " " + birth_name + " " + current_name) + "\n";
    }
    output += "Name: " + normalizedWhitespace(first + " " + middle + " " + current_name) + "\n";
    output += "Birth name: " + normalizedWhitespace(first + " " + middle + " " + birth_name) + "\n";
    if (!field("BirthDate").empty()) output += "Birth date: " + field("BirthDate") + "\n";
    if (!field("BirthLocation").empty()) output += "Birth location: " + field("BirthLocation") + "\n";
    if (!field("DeathDate").empty()) output += "Death date: " + field("DeathDate") + "\n";
    if (!field("DeathLocation").empty()) output += "Death location: " + field("DeathLocation") + "\n";
    const std::string bio = field("bio");
    if (!bio.empty()) output += "\nBiography\n" + bio + "\n";
    return output;
}

std::string renderedJsonString(const std::string_view object, const std::string_view key) {
    auto member = json::findJsonMember(object, key);
    if (!member || !*member) return {};
    return jsonStringValue(**member, "rendered");
}

std::string percentDecode(const std::string_view value) {
    std::string output;
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '%' && index + 2 < value.size()) {
            const auto hex = [](const char character) -> int {
                if (character >= '0' && character <= '9') return character - '0';
                if (character >= 'a' && character <= 'f') return character - 'a' + 10;
                if (character >= 'A' && character <= 'F') return character - 'A' + 10;
                return -1;
            };
            const int high = hex(value[index + 1]);
            const int low_digit = hex(value[index + 2]);
            if (high >= 0 && low_digit >= 0) {
                output.push_back(static_cast<char>((high << 4) + low_digit));
                index += 2;
                continue;
            }
        }
        output.push_back(value[index]);
    }
    return output;
}

std::string jsonStringAt(const std::string_view json, const std::size_t position) {
    std::size_t cursor = position;
    json::skipWhitespace(json, cursor);
    auto parsed = json::parseJsonString(json, cursor);
    return parsed ? std::move(*parsed) : std::string{};
}

std::string mediaWikiParseText(const std::string_view json) {
    const std::size_t text_key = json.find("\"text\"");
    if (text_key == std::string_view::npos) return {};
    const std::size_t star_key = json.find("\"*\"", text_key);
    if (star_key == std::string_view::npos) return {};
    const std::size_t colon = json.find(':', star_key + 3);
    if (colon == std::string_view::npos) return {};
    return jsonStringAt(json, colon + 1);
}

std::string fetchMediaWikiMetadata(const std::string& url, const std::stop_token stop_token) {
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return {};
    const std::size_t path_start = url.find('/', scheme_end + 3);
    if (path_start == std::string::npos) return {};
    const std::size_t wiki = url.find("/wiki/", path_start);
    if (wiki != path_start) return {};
    std::string title = percentDecode(std::string_view(url).substr(wiki + 6));
    const std::size_t title_end = title.find_first_of("?#");
    if (title_end != std::string::npos) title.resize(title_end);
    while (!title.empty() && title.back() == '/') title.pop_back();
    if (title.empty()) return {};
    const std::string origin = url.substr(0, path_start);
    const std::string api = origin + "/api.php?action=parse&page=" + percentEncode(title) +
                            "&prop=text%7Cdisplaytitle&format=json&redirects=1";
    auto body = fetchSimpleText(api, stop_token);
    if (!body) return {};
    const std::string html = mediaWikiParseText(*body);
    if (html.empty()) return {};
    const HtmlExtraction extracted = extractHtmlContent("<html><body>" + html + "</body></html>", url);
    std::string content = extracted.content;
    if (content.empty()) content = stripMarkup(html);
    if (content.empty()) return {};
    std::string display_title;
    const std::size_t display_key = body->find("\"displaytitle\"");
    if (display_key != std::string::npos) {
        const std::size_t display_colon = body->find(':', display_key + 15);
        if (display_colon != std::string::npos) display_title = jsonStringAt(*body, display_colon + 1);
    }
    if (!display_title.empty()) content += "\n\nPage title: " + stripMarkup(display_title) + "\n";
    return content;
}

void renderHnComments(const std::string_view node_json, std::string& output, const int depth) {
    auto author = json::jsonStringMember(node_json, "author");
    auto text = json::jsonStringMember(node_json, "text");
    std::string line(static_cast<std::size_t>(depth) * 2, ' ');
    line += "- ";
    if (author && *author && !(*author)->empty()) line += "**" + **author + "**: ";
    if (text && *text) line += normalizedWhitespace(decodeHtmlEntities(stripMarkup(**text)));
    if (line.size() > static_cast<std::size_t>(depth) * 2 + 4) {
        output += line;
        output += char(10);
    }
    auto children = json::findJsonMember(node_json, "children");
    if (children && *children) {
        auto elements = json::jsonArrayElements(**children);
        if (elements) {
            for (const std::string_view child : *elements) {
                if (depth < 12) renderHnComments(child, output, depth + 1);
            }
        }
    }
}

std::string fetchHackerNewsThread(const std::string& url, const std::stop_token stop_token) {
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return {};
    const std::size_t host_start = scheme_end + 3;
    const std::size_t host_end = url.find('/', host_start);
    const std::string host = host_end == std::string::npos ? url.substr(host_start) : url.substr(host_start, host_end - host_start);
    if (host != "news.ycombinator.com") return {};
    if (url.find("item", host_end == std::string::npos ? url.size() : host_end) == std::string::npos) return {};
    const std::size_t id_pos = url.find("id=");
    if (id_pos == std::string::npos) return {};
    std::string id = url.substr(id_pos + 3);
    const std::size_t amp = id.find('&');
    if (amp != std::string::npos) id.resize(amp);
    if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) return {};
    auto body = fetchSimpleText("https://hn.algolia.com/api/v1/items/" + id, stop_token);
    if (!body) return {};
    std::string output;
    auto title = json::jsonStringMember(*body, "title");
    if (title && *title && !(*title)->empty()) output += "Story: " + **title + char(10);
    auto story_url = json::jsonStringMember(*body, "url");
    if (story_url && *story_url && !(*story_url)->empty()) output += "Link: " + **story_url + char(10);
    auto points = json::scalarMember(*body, "points");
    if (points && *points != "null") output += "Points: " + std::string(*points) + char(10);
    if (!output.empty()) output += char(10);
    auto text = json::jsonStringMember(*body, "text");
    if (text && *text && !(*text)->empty()) {
        output += normalizedWhitespace(decodeHtmlEntities(stripMarkup(**text)));
        output += char(10) + std::string(1, char(10));
    }
    renderHnComments(*body, output, 0);
    return output;
}

std::string fetchWordpressMetadata(const std::string& url, const std::stop_token stop_token) {
    const std::string slug = lastUrlPathSegment(url);
    if (slug.empty() || slug.find('.') != std::string::npos) return {};
    const std::size_t scheme_end = url.find("://");
    const std::size_t path = url.find('/', scheme_end + 3);
    const std::string origin = path == std::string::npos ? url : url.substr(0, path);
    const std::string api = origin + "/wp-json/wp/v2/posts?slug=" + percentEncode(slug);
    auto body = fetchSimpleText(api, stop_token);
    if (!body) return {};
    auto posts = json::jsonArrayElements(*body);
    if (!posts || posts->empty()) return {};
    const std::string_view post = posts->front();
    const std::string title = stripMarkup(renderedJsonString(post, "title"));
    std::string content_html = renderedJsonString(post, "content");
    if (content_html.empty()) content_html = renderedJsonString(post, "excerpt");
    const HtmlExtraction extracted = extractHtmlContent("<html><body>" + content_html + "</body></html>", url);
    std::string content = extracted.content;
    if (content.empty()) content = stripMarkup(content_html);
    if (title.empty() && content.empty()) return {};
    std::string output = content;
    if (!title.empty()) {
        if (!output.empty()) output += "\n\n";
        output += "Page title: " + title + "\n";
    }
    return output;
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

bool looksLikeAccessChallenge(const std::string& content) {
    const std::string head = lower(content.substr(0, 3000));
    static constexpr std::array patterns{
        "just a moment", "access denied", "attention required", "pardon our interruption",
        "prove your humanity", "verify you are human", "are you a robot", "security check",
        "security verification", "client challenge", "not a bot", "please enable js",
        "please enable javascript", "enable javascript and cookies", "unusual traffic",
        "request unsuccessful", "403 forbidden", "please hold a moment", "authenticating...",
    };
    return std::ranges::any_of(patterns, [&](const std::string_view pattern) { return head.find(pattern) != std::string::npos; });
}

bool looksLikeJsShell(const std::string& html, const std::string& content) {
    if (content.size() >= 2000 || html.size() < 15000) return false;
    const std::string head = lower(html.substr(0, std::min(html.size(), static_cast<std::size_t>(120000))));
    static constexpr std::array markers{
        "id=\"root\"", "id=\"app\"", "id=\"__next\"", "id=\"___gatsby\"", "data-reactroot",
        "ng-version", "ng-app", "data-v-", "vue", "window.__next", "__nuxt", "elm-app",
        "you need to enable javascript", "javascript is required", "javascript is disabled",
        "please enable javascript", "enable javascript to", "javascript to run this app",
    };
    return std::ranges::any_of(markers, [&](const std::string_view marker) { return head.find(marker) != std::string::npos; });
}

bool browserFallbackStatus(const int status) {
    return status == 202 || status == 401 || status == 403 || status == 406 || status == 418 ||
           status == 429 || status == 451 || status == 503;
}

std::string resolveUrlSimple(const std::string& href, const std::string& base_url) {
    if (href.empty() || href.starts_with('#') || href.starts_with("javascript:") || href.starts_with("mailto:")) return {};
    if (href.starts_with("http://") || href.starts_with("https://")) return href;
    const std::size_t scheme_end = base_url.find("://");
    if (scheme_end == std::string::npos) return {};
    const std::string scheme = base_url.substr(0, scheme_end);
    const std::size_t authority_start = scheme_end + 3;
    const std::size_t path_start = base_url.find('/', authority_start);
    const std::string origin = base_url.substr(0, path_start);
    if (href.starts_with("//")) return scheme + ":" + href;
    if (href.starts_with('/')) return origin + href;
    std::string base_path = path_start == std::string::npos ? "/" : base_url.substr(path_start);
    const std::size_t slash = base_path.find_last_of('/');
    base_path.resize(slash == std::string::npos ? 1 : slash + 1);
    return origin + base_path + href;
}

std::optional<std::string> findNextPageUrl(const std::string& html, const std::string& base_url) {
    HtmlDocumentPtr document(lxb_html_document_create());
    if (document == nullptr) return std::nullopt;
    if (lxb_html_document_parse(document.get(), reinterpret_cast<const lxb_char_t*>(html.data()), html.size()) != LXB_STATUS_OK) return std::nullopt;
    std::vector<lxb_dom_node_t*> stack;
    stack.push_back(lxb_dom_interface_node(document.get()));
    while (!stack.empty()) {
        lxb_dom_node_t* cur = stack.back();
        stack.pop_back();
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            const std::string tag = elementName(cur);
            if (tag == "a" || tag == "link" || tag == "area") {
                const std::string rel = lower(attribute(cur, "rel"));
                bool is_next = rel == "next" || rel.find("next ") != std::string::npos || rel.find(" next") != std::string::npos;
                if (!is_next && tag == "a") {
                    const std::string label = lower(attribute(cur, "aria-label"));
                    is_next = label == "next" || label == "next page";
                }
                if (!is_next && tag == "a") {
                    std::string text = lower(normalizedWhitespace(nodeText(cur)));
                    // Strip trailing ASCII chevrons and UTF-8 right-guillemet
                    // sequences (0xC2 0xBB) byte by byte.
                    for (;;) {
                        if (!text.empty() && (text.back() == '>' || text.back() == ' ')) {
                            text.pop_back();
                        } else if (text.size() >= 2 && static_cast<unsigned char>(text[text.size() - 2]) == 0xC2 &&
                                   static_cast<unsigned char>(text.back()) == 0xBB) {
                            text.resize(text.size() - 2);
                        } else {
                            break;
                        }
                    }
                    is_next = text == "next" || text == "next page";
                }
                if (is_next) {
                    const std::string href = attribute(cur, "href");
                    const std::string resolved = resolveUrlSimple(href, base_url);
                    if (!resolved.empty()) return resolved;
                }
            }
        }
        for (lxb_dom_node_t* c = cur->first_child; c != nullptr; c = c->next) stack.push_back(c);
    }
    return std::nullopt;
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
    const int requested_pdf_page = preferredPdfPage(*url);
    auto valid_url = validatedUrl(std::move(*url));
    if (!valid_url) return std::unexpected(valid_url.error());
    if (*max_characters == 0) return std::unexpected("max_chars must be greater than zero");
    if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");

    const std::array<std::string, 2> headers{
        "Accept: text/html,application/xhtml+xml,text/plain,application/json,application/xml;q=0.8,*/*;q=0.5",
        "Accept-Language: en-US,en;q=0.8",
    };
    const std::string doi = extractDoi(*valid_url);
    const auto metadata_fallback = [&](const bool allow_browser) -> std::optional<ToolResult> {
        std::string metadata = fetchWikitreeMetadata(*valid_url, stop_token);
        std::string metadata_source = "WikiTree API";
        if (metadata.empty()) {
            metadata = fetchMediaWikiMetadata(*valid_url, stop_token);
            metadata_source = "MediaWiki API";
        }
        if (metadata.empty()) {
            metadata = fetchWordpressMetadata(*valid_url, stop_token);
            metadata_source = "WordPress REST API";
        }
        if (metadata.empty() && allow_browser) {
            const std::string rendered = renderWithBrowser(*valid_url, stop_token);
            if (!rendered.empty()) {
                const HtmlExtraction extracted = extractHtmlContent(rendered, *valid_url);
                if (!extracted.content.empty()) {
                    if (!extracted.title.empty()) metadata += "Title: " + extracted.title + "\n";
                    if (!extracted.author.empty()) metadata += "Author: " + extracted.author + "\n";
                    if (!extracted.journal.empty()) metadata += "Journal: " + extracted.journal + "\n";
                    if (!extracted.published.empty()) metadata += "Published: " + extracted.published + "\n";
                    if (!extracted.doi.empty()) metadata += "DOI: " + extracted.doi + "\n";
                    if (!extracted.description.empty()) metadata += "Description: " + extracted.description + "\n";
                    if (!extracted.keywords.empty()) metadata += "Keywords: " + extracted.keywords + "\n";
                    if (!metadata.empty()) metadata += "\n";
                    metadata += extracted.content;
                    metadata_source = "browser-rendered origin";
                }
            }
        }
        if (metadata.empty()) {
            metadata = fetchOpenAlexPdf(doi, hostFromUrl(*valid_url), stop_token);
            metadata_source = "OpenAlex alternate PDF";
        }
        if (metadata.empty()) {
            metadata = fetchCrossrefMetadata(doi, stop_token);
            metadata_source = "Crossref API";
        }
        if (metadata.empty()) return std::nullopt;
        if (!query->empty()) metadata = filterForQuery(metadata, *query);
        metadata = sliceOutput(metadata, *offset, *max_characters);
        std::string output;
        output += "Source: " + *valid_url + "\n";
        output += "Status: 200\n";
        output += "Metadata-Source: " + metadata_source + (metadata_source.find("browser-rendered") != std::string::npos ? "" : " (origin unavailable)") + "\n\n";
        output += metadata;
        return ToolResult{.output = std::move(output), .edit = {}};
    };
    if (hostFromUrl(*valid_url) == "news.ycombinator.com") {
        std::string hn = fetchHackerNewsThread(*valid_url, stop_token);
        if (!hn.empty()) {
            if (!query->empty()) hn = filterForQuery(hn, *query);
            hn = sliceOutput(hn, *offset, *max_characters);
            std::string output;
            output += "Source: " + *valid_url + "\n";
            output += "Status: 200\n";
            output += "Content-Source: Hacker News API\n\n";
            output += hn;
            return ToolResult{.output = std::move(output), .edit = {}};
        }
    }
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
    if (!response) {
        if (auto fallback = metadata_fallback(true)) return *fallback;
        return std::unexpected(response.error().message);
    }
    if (response->status < 200 || response->status >= 300) {
        if (auto fallback = metadata_fallback(browserFallbackStatus(response->status))) return *fallback;
        return std::unexpected("Fetch returned HTTP " + std::to_string(response->status));
    }
    if (response->body.empty()) {
        if (auto fallback = metadata_fallback(true)) return *fallback;
        return std::unexpected("Fetch returned an empty response");
    }

    const std::string content_type = lower(response->content_type);
    const bool pdf = content_type.find("pdf") != std::string::npos || response->body.starts_with("%PDF-");
    const bool html = !pdf && (content_type.find("html") != std::string::npos ||
                               response->body.find_first_of("<") != std::string::npos);
    std::string content;
    std::string title;
    std::string description;
    std::string author;
    std::string keywords;
    std::string journal;
    std::string published;
    std::string citation_doi;
    if (pdf) {
        content = extractPdfText(response->body, requested_pdf_page);
        if (content.empty()) return std::unexpected("No readable PDF text could be extracted");
    } else if (!html || *raw) {
        content = response->body;
    } else {
        const HtmlExtraction extracted = extractHtmlContent(response->body, response->effective_url.empty() ? *valid_url : response->effective_url);
        content = extracted.content;
        title = extracted.title;
        description = extracted.description;
        author = extracted.author;
        keywords = extracted.keywords;
        journal = extracted.journal;
        published = extracted.published;
        citation_doi = extracted.doi;
        if (content.empty()) {
            if (auto fallback = metadata_fallback(true)) return *fallback;
            return std::unexpected("No readable main content could be extracted");
        }
        if (content.size() < 500 || looksLikeAccessChallenge(content) || looksLikeJsShell(response->body, content)) {
            if (auto fallback = metadata_fallback(true)) return *fallback;
        }
        if (!*raw) {
            std::string page_url = response->effective_url.empty() ? *valid_url : response->effective_url;
            std::string page_html = response->body;
            std::unordered_set<std::string> seen_urls{page_url};
            for (int page = 0; page < 2; ++page) {
                const std::optional<std::string> next_url = findNextPageUrl(page_html, page_url);
                if (!next_url || seen_urls.contains(*next_url)) break;
                if (hostFromUrl(*next_url) != hostFromUrl(page_url)) break;
                auto next_response = performHttpRequest({.method = HttpMethod::Get,
                                                         .url = *next_url,
                                                         .headers = headers,
                                                         .body = {},
                                                         .idle_timeout_seconds = 8,
                                                         .total_timeout_seconds = 15,
                                                         .maximum_response_bytes = maximum_fetch_bytes,
                                                         .stop_token = stop_token,
                                                         .redirect_limit = 5,
                                                         .user_agent = browser_user_agent});
                if (!next_response || next_response->status < 200 || next_response->status >= 300 || next_response->body.empty()) break;
                if (lower(next_response->content_type).find("html") == std::string::npos) break;
                const std::string next_effective = next_response->effective_url.empty() ? *next_url : next_response->effective_url;
                const HtmlExtraction next_extracted = extractHtmlContent(next_response->body, next_effective);
                if (next_extracted.content.size() < 200) break;
                content += "\n\n---\n\n" + next_extracted.content;
                seen_urls.insert(*next_url);
                page_url = next_effective;
                page_html = next_response->body;
            }
        }
    }

    if (!query->empty()) content = filterForQuery(content, *query);
    content = sliceOutput(content, *offset, *max_characters);

    std::string output;
    output += "Source: " + (response->effective_url.empty() ? *valid_url : response->effective_url) + "\n";
    output += "Status: " + std::to_string(response->status) + "\n";
    if (!title.empty()) output += "Title: " + title + "\n";
    if (!description.empty()) output += "Description: " + description + "\n";
    if (!author.empty()) output += "Author: " + author + "\n";
    if (!journal.empty()) output += "Journal: " + journal + "\n";
    if (!published.empty()) output += "Published: " + published + "\n";
    if (!citation_doi.empty()) output += "DOI: " + citation_doi + "\n";
    if (!keywords.empty()) output += "Keywords: " + keywords + "\n";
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
