// search_cli.cpp
// Simple command line program to test searching and ranking.
//
// Compile: g++ -O2 -std=c++17 test.cpp -o test
// Run:     ./search_cli [dataFolder]      (default folder is the current one)

#include <iostream>
#include <chrono>
#include <iomanip>
#include "search_engine.h"

using namespace std;

void printResults(IndexLoader& index, const vector<SearchResult>& results, int howMany) {
    int shown = min(howMany, (int)results.size());
    for (int i = 0; i < shown; i++) {
        const DocInfo& doc = index.docs[results[i].docId];

        cout << (i + 1) << ". ";
        if (doc.postType == 1) {
            cout << doc.title;
        } else {
            cout << "[Answer] ";
            auto it = index.postIdToDocId.find(doc.parentId);
            if (it != index.postIdToDocId.end())
                cout << "to: " << index.docs[it->second].title;
            else
                cout << doc.snippet.substr(0, 80);
        }
        cout << "  (matched " << results[i].matchedWords << ", score " << fixed << setprecision(2) << results[i].score << ")\n";
        cout << "   link: " << getPostUrl(doc) << endl;
    }
}

int main(int argc, char* argv[]) {
    string dataFolder = "output";
    if (argc >= 2) dataFolder = argv[1];

    IndexLoader index;
    auto loadStart = chrono::steady_clock::now();
    if (!index.loadAll(dataFolder)) return 1;
    auto loadEnd = chrono::steady_clock::now();
    cout << "Loaded " << index.totalDocs() << " documents and " << index.lexicon.size()
         << " words in " << chrono::duration_cast<chrono::milliseconds>(loadEnd - loadStart).count()
         << " ms" << endl;

    string query;
    while (true) {
        cout << "\nSearch (type exit to quit): ";
        if (!getline(cin, query)) break;
        if (query == "exit") break;
        if (query.empty()) continue;

        vector<string> unknownWords;
        vector<pair<string, vector<string>>> expansions;
        auto start = chrono::steady_clock::now();
        vector<SearchResult> results = searchQuery(index, query, unknownWords, &expansions);
        auto end = chrono::steady_clock::now();

        for (const auto& exp : expansions) {
            cout << "Expanded '" << exp.first << "' -> ";
            for (size_t i = 0; i < exp.second.size(); i++) {
                cout << exp.second[i] << (i + 1 < exp.second.size() ? ", " : "");
            }
            cout << endl;
        }
        for (const string& word : unknownWords) cout << "Word not found: " << word << endl;
        cout << results.size() << " results in "
             << chrono::duration_cast<chrono::milliseconds>(end - start).count() << " ms" << endl;
        printResults(index, results, 10);
    }
    return 0;
}