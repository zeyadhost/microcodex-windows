// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

// This fixture intentionally includes the implementation file: the extractor is
// internal to web_fetch.cpp, and these tests exercise its exact heuristics
// without duplicating them or starting a network/model session.
#include "../web_fetch.cpp"

#include <iostream>
#include <string_view>
#include <vector>

namespace microcodex {
namespace {

std::string extractFixture(const std::string& html, const std::string& query = {}) {
    HtmlDocumentPtr document(lxb_html_document_create());
    if (!document) return {};
    if (lxb_html_document_parse(document.get(), reinterpret_cast<const lxb_char_t*>(html.data()), html.size()) !=
        LXB_STATUS_OK) {
        return {};
    }
    Renderer renderer{.base_url = "https://example.com/docs/guide/index.html"};
    std::string output;
    renderer.renderChildren(chooseContentRoot(document.get()), output);
    if (!query.empty()) output = filterForQuery(output, query);
    return output;
}

bool contains(const std::string& output, const std::string_view needle) { return output.find(needle) != std::string::npos; }

int failure(const std::string_view message, const std::string& output) {
    std::cerr << "webfetch fixture failed: " << message << "\n--- output ---\n" << output << "\n--------------\n";
    return 1;
}

int run() {
    {
        const std::string html = R"html(<html><body>
<nav><a href='/home'>Home</a><a href='/docs'>Docs</a></nav>
<div id='content'><article><h1>Parser guide</h1><p>The parser accepts broken HTML and builds a document tree.</p><p>It preserves links, tables, lists, and code.</p></article></div>
<aside><p>Related products and advertisements</p></aside><footer><p>Copyright and navigation</p></footer>
</body></html>)html";
        const std::string output = extractFixture(html);
        if (!contains(output, "# Parser guide")) return failure("article heading missing", output);
        if (!contains(output, "accepts broken HTML")) return failure("article body missing", output);
        if (contains(output, "Related products") || contains(output, "Copyright")) return failure("boilerplate leaked", output);
    }
    {
        const std::string html = R"html(<html><body><main><h1>API</h1>
<p>Use <code>fetch</code> carefully.</p><p>Call <code><a href='#len'>len</a></code> first.</p><p>Documented fact.<sup class='reference'><a href='#cite_note-1'>1</a></sup></p><pre>line one

line three</pre>
<table><tr><th>Name</th><th>Value</th></tr><tr><td>a|b</td><td>two</td></tr></table>
<p>See <a href="../reference/types.html#result">the type reference</a>.</p>
</main></body></html>)html";
        const std::string output = extractFixture(html);
        if (!contains(output, "`len` first")) return failure("inline code link malformed", output);
        if (contains(output, "fact.1") || contains(output, "cite_note")) return failure("citation marker leaked", output);
        if (!contains(output, "```\nline one\n\nline three\n```")) return failure("fenced code malformed", output);
        if (!contains(output, "a\\|b")) return failure("table pipe not escaped", output);
        if (!contains(output, "https://example.com/docs/reference/types.html#result")) return failure("relative URL not normalized", output);
    }
    {
        const std::string html = R"html(<html><head><script type='application/ld+json'>{"@type":"Article","articleBody":"Structured article fallback body."}</script></head><body><main><p>x</p></main></body></html>)html";
        HtmlDocumentPtr document(lxb_html_document_create());
        if (!document) return 1;
        lxb_html_document_parse(document.get(), reinterpret_cast<const lxb_char_t*>(html.data()), html.size());
        std::string body;
        findJsonLd(reinterpret_cast<lxb_dom_node_t*>(document.get()), body);
        if (body != "Structured article fallback body.") return failure("JSON-LD articleBody not found", body);
    }
    {
        const std::string html = R"html(<html><body><main>
<h2>First</h2><p>Unrelated prose about installation.</p><pre>alpha

omega</pre><h2>Second</h2><p>The timeout controls retries.</p>
</main></body></html>)html";
        const std::string output = extractFixture(html, "timeout retries");
        if (!contains(output, "timeout controls retries")) return failure("query-relevant prose missing", output);
        if (contains(output, "alpha")) return failure("irrelevant fenced block leaked", output);
    }
    {
        const std::string html = R"html(<html><body><main><h1>Install</h1>
<ul><li>Prepare the workspace<ul><li>Create the directory</li><li>Enter it</li></ul></li><li>Run the installer</li></ul>
<ol class='references'><li>Citation noise that should not be extracted</li></ol>
</main></body></html>)html";
        const std::string output = extractFixture(html);
        if (!contains(output, "- Prepare the workspace\n  - Create the directory\n  - Enter it\n- Run the installer")) {
            return failure("nested list structure malformed", output);
        }
        if (contains(output, "Citation noise")) return failure("reference list leaked", output);
    }
    return 0;
}

}  // namespace
}  // namespace microcodex

int main() { return microcodex::run(); }
