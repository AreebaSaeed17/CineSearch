// search_demo.cpp : command-line test driver for QueryEngine.
// Type a query, see the top results, which similar words were added, and the time taken.
//   :sem  turns semantic search on/off      :more  shows the next 10 results      :quit  exits
// Build: g++ -O2 -std=c++17 search_demo.cpp -o search_demo

#include <chrono>
#include "query_engine.h"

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
        if (text.size() > 70) text = text.substr(0, 70) + "...";
        labels.push_back(string(f[2] == "1" ? "[Q] " : "[A] ") + text + "   (score " + f[3] + ", views " + f[4] + ")");
    }
    return labels;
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