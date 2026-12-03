// search_demo.cpp : command-line test driver for QueryEngine + ContentAdder.
// Type a query, see the top results, which similar words were added, and the time taken.
//   :sem               turns semantic search on/off          :more   shows the next 10 results
//   :addjson <file>    adds the documents of a JSON file     :addtext <file>  adds a text file as one document
//   :add               adds one document typed by hand       :quit   exits
// Build: g++ -O2 -std=c++17 search_demo.cpp -o search_demo

#include <chrono>
#include "content_adder.h"

string shorten(const string& text, size_t n) { return text.size() > n ? text.substr(0, n) + "..." : text; }

// only for this demo: load a short text per document from docs.txt (tab-separated:
// docId, postId, postType, score, views, date, tags, title, snippet, parentId)
vector<string> loadDocLabels() {
    vector<string> labels;
    ifstream in("docs.txt");
    string line;
    while (getline(in, line)) {
        vector<string> f;
        size_t start = 0;
        while (f.size() < 9) {
            size_t tab = line.find('\t', start);
            if (tab == string::npos) { f.push_back(line.substr(start)); break; }
            f.push_back(line.substr(start, tab - start));
            start = tab + 1;
        }
        if (f.size() < 9) { labels.push_back("?"); continue; }
        string text = f[7].empty() ? f[8] : f[7];            // answers have no title: use the snippet
        labels.push_back(string(f[2] == "1" ? "[Q] " : "[A] ") + shorten(text, 70) + "   (score " + f[3] + ", views " + f[4] + ")");
    }
    return labels;
}

string trim(const string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == string::npos ? "" : s.substr(a, b - a + 1);
}

int main() {
    QueryEngine engine(3);
    if (!engine.init()) {
        cout << "Could not load lexicon.txt / barrels. Run build_forward, build_inverted and build_barrels first." << endl;
        return 1;
    }
    bool useSemantic = engine.hasSemantic();
    cout << "semantic search: " << (useSemantic ? "ON" : "OFF (similar_words.txt not found)") << endl;
    vector<string> labels = loadDocLabels();

    // adding documents: the listener keeps the demo's display labels up to date
    // (the ranking code would use the same hook to remember score/views/date of new documents)
    ContentAdder adder(engine);
    adder.setListener([&](int docId, const NewDocument& d) {
        if ((int)labels.size() <= docId) labels.resize(docId + 1, "(new document)");
        string text = d.title.empty() ? d.body : d.title;
        labels[docId] = "[NEW] " + shorten(text, 70) + "   (score " + d.score + ", views " + d.views + ")";
    });

    string query, lastQuery;
    size_t offset = 0;
    while (true) {
        cout << "\nsearch> ";
        if (!getline(cin, query) || query == ":quit") break;
        if (query == ":sem") {
            useSemantic = !useSemantic && engine.hasSemantic();
            cout << "semantic search " << (useSemantic ? "ON" : "OFF") << endl;
            continue;
        }

        // ---- adding content ----
        if (query.rfind(":addjson ", 0) == 0) {
            BatchResult b = adder.addFromJsonFile(trim(query.substr(9)));
            cout << "added " << b.added << ", skipped " << b.skipped << " in " << b.ms << " ms";
            if (!b.docIds.empty()) cout << "  (docIds " << b.docIds.front() << " to " << b.docIds.back() << ")";
            cout << endl;
            for (const string& e : b.errors) cout << "  problem: " << e << endl;
            continue;
        }
        if (query.rfind(":addtext ", 0) == 0) {
            AddResult r = adder.addFromTextFile(trim(query.substr(9)));
            if (r.ok) cout << "added docId " << r.docId << " (" << r.newWords << " new words) in " << r.ms << " ms" << endl;
            else      cout << "not added: " << r.error << endl;
            continue;
        }
        if (query == ":add") {
            NewDocument d;
            cout << "  title: ";  getline(cin, d.title);
            cout << "  tags (comma separated, optional): ";  getline(cin, d.tags);
            cout << "  text: ";   getline(cin, d.body);
            if (d.body.empty()) d.body = d.title;
            AddResult r = adder.addManual(d);
            if (r.ok) cout << "added docId " << r.docId << " (" << r.newWords << " new words) in " << r.ms << " ms" << endl;
            else      cout << "not added: " << r.error << endl;
            continue;
        }

        // ---- searching ----
        if (query == ":more") { offset += 10; query = lastQuery; }
        else                  { offset = 0;   lastQuery = query; }

        auto startTime = chrono::steady_clock::now();
        SearchOutput out = engine.search(query, useSemantic, offset, 10);
        double ms = chrono::duration<double, milli>(chrono::steady_clock::now() - startTime).count();

        for (const string& w : out.ignoredWords) cout << "  (not found anywhere, ignored: " << w << ")" << endl;
        for (const auto& e : out.expansions) {
            cout << "  \"" << e.first << "\" also searched as:";
            for (const string& s : e.second) cout << " " << s;
            cout << endl;
        }
        cout << out.totalMatches << " results in " << ms << " ms" << endl;
        for (const SearchResult& r : out.results) {
            string label = (size_t)r.docId < labels.size() ? labels[r.docId] : "(new document)";
            cout << "  docId " << r.docId << "  score " << r.score << "  " << label << endl;
        }
    }
    return 0;
}