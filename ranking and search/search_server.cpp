// search_server.cpp
// Runs the C++ search engine as a background process for the web app (app.py).
//
// It loads the index ONCE, prints READY, and then waits for queries on stdin.
// Every query is one line:     query <TAB> page <TAB> perPage <TAB> kind
//                               (kind = all | question | answer)
// Every answer is one line of JSON on stdout.
//
// Compile (from the CineSearch folder):
//   g++ -O2 -std=c++17 "ranking and search/search_server.cpp" -o search_server.exe
// Run (app.py does this for you):
//   search_server.exe output

#include <iostream>
#include <sstream>
#include <chrono>
#include "search_engine.h"
using namespace std;

// Makes text safe to put inside a JSON string: escapes quotes, backslashes and control characters.
string jsonEscape(const string& text) {
    string out;
    for (unsigned char c : text) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c < 0x20) {
            char buffer[8];
            snprintf(buffer, sizeof(buffer), "\\u%04x", c);
            out += buffer;
        }
        else out += (char)c;
    }
    return out;
}

// "sci-fi,time-travel" -> ["sci-fi","time-travel"]
string tagsToJsonArray(const string& tags) {
    string out = "[";
    stringstream stream(tags);
    string tag;
    bool first = true;
    while (getline(stream, tag, ',')) {
        if (tag.empty()) continue;
        if (!first) out += ",";
        out += "\"" + jsonEscape(tag) + "\"";
        first = false;
    }
    return out + "]";
}

// One search result as a JSON object
string resultToJson(IndexLoader& index, const SearchResult& result) {
    const DocInfo& doc = index.docs[result.docId];

    // for an answer, also give the title of its question (if we have it)
    string questionTitle = "";
    if (doc.postType == 2) {
        auto it = index.postIdToDocId.find(doc.parentId);
        if (it != index.postIdToDocId.end()) questionTitle = index.docs[it->second].title;
    }

    char scoreText[32];
    snprintf(scoreText, sizeof(scoreText), "%.2f", result.score);

    ostringstream json;
    json << "{"
         << "\"doc_id\":" << result.docId << ","
         << "\"post_id\":\"" << jsonEscape(doc.postId) << "\","
         << "\"type\":\"" << (doc.postType == 1 ? "question" : "answer") << "\","
         << "\"title\":\"" << jsonEscape(doc.title) << "\","
         << "\"question_title\":\"" << jsonEscape(questionTitle) << "\","
         << "\"snippet\":\"" << jsonEscape(doc.snippet) << "\","
         << "\"score\":" << scoreText << ","
         << "\"matched_words\":" << result.matchedWords << ","
         << "\"votes\":" << doc.score << ","
         << "\"views\":" << doc.views << ","
         << "\"date\":\"" << jsonEscape(doc.date) << "\","
         << "\"tags\":" << tagsToJsonArray(doc.tags) << ","
         << "\"url\":\"" << jsonEscape(getPostUrl(doc)) << "\""
         << "}";
    return json.str();
}

int main(int argc, char* argv[]) {
    string dataFolder = "output";
    if (argc >= 2) dataFolder = argv[1];

    IndexLoader index;
    if (!index.loadAll(dataFolder)) return 1;

    SemanticExpander semantic;
    bool semanticReady = semantic.load(dataFolder + "/similar_words.txt");
    cerr << "Semantic search: " << (semanticReady ? "enabled" : "disabled (file missing)") << endl;

    cout << "READY" << endl;   // app.py waits for this line

    string line;
    while (getline(cin, line)) {
        // split the request line at the tabs
        vector<string> parts;
        stringstream lineStream(line);
        string part;
        while (getline(lineStream, part, '\t')) parts.push_back(part);

        if (parts.size() < 4) {
            cout << "{\"error\":\"bad request\"}" << endl;
            continue;
        }
        string query = parts[0];
        int page = max(1, atoi(parts[1].c_str()));
        int perPage = max(1, atoi(parts[2].c_str()));
        string kind = parts[3];

        auto start = chrono::steady_clock::now();

        vector<string> unknownWords;
        vector<SearchResult> results = searchQuery(index, query, unknownWords, semanticReady ? &semantic : nullptr);

        // keep only the wanted kind, count them all, and keep only the requested page
        int total = 0;
        int firstIndex = (page - 1) * perPage;
        vector<SearchResult> pageResults;
        for (const SearchResult& result : results) {
            int type = index.docs[result.docId].postType;
            if (kind == "question" && type != 1) continue;
            if (kind == "answer" && type != 2) continue;

            if (total >= firstIndex && (int)pageResults.size() < perPage) pageResults.push_back(result);
            total++;
        }

        auto end = chrono::steady_clock::now();
        long long timeMs = chrono::duration_cast<chrono::milliseconds>(end - start).count();

        ostringstream json;
        json << "{\"total\":" << total
             << ",\"page\":" << page
             << ",\"per_page\":" << perPage
             << ",\"time_ms\":" << timeMs
             << ",\"unknown_words\":[";
        for (size_t i = 0; i < unknownWords.size(); i++) {
            if (i > 0) json << ",";
            json << "\"" << jsonEscape(unknownWords[i]) << "\"";
        }
        json << "],\"results\":[";
        for (size_t i = 0; i < pageResults.size(); i++) {
            if (i > 0) json << ",";
            json << resultToJson(index, pageResults[i]);
        }
        json << "]}";

        cout << json.str() << endl;   // endl also flushes, so Python receives it immediately
    }
    return 0;
}
