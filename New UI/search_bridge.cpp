// search_bridge.cpp
// Connects the web UI to the REAL backend: barrels.h (inverted index on disk), ranking.h (scoring),
// semantic.h (similar words from GloVe), text_utils.h (tokenizer). Flask talks to this program over a pipe.
//
// Build (from the repo root):  g++ -O2 -std=c++17 bridge/search_bridge.cpp -o search_bridge
// Run:                         ./search_bridge <folder with the generated files>
//
// Needs in that folder: lexicon.txt, docs.txt, barrels_meta.txt, barrel_N.txt/.idx
// Optional:             similar_words.txt (semantic search is switched off without it), delta_index.txt
//
// Protocol (one request per line on stdin, one JSON line back on stdout; "READY" is printed after loading):
//   search<TAB>query<TAB>page<TAB>perPage<TAB>type<TAB>semantic      type: all | question | answer, semantic: 0 | 1
//   stats
#include <chrono>
#include <cmath>
#include <ctime>
#include <unordered_set>
#ifdef _WIN32
#include <direct.h>
#define CHDIR _chdir
#else
#include <unistd.h>
#define CHDIR chdir
#endif
#include <string>

inline std::string& barrelFolder() { static std::string f = "."; return f; }

#include "../ranking and search/ranking.h"
#include "../semantic/semantic.h"
#include "../indexing-phase1/text_utils.h"



const int ADDED_POST_BASE = 2000000000;   // documents added from the UI get postId = this + docId (real Stack Exchange ids are far smaller)
const double SEMANTIC_WEIGHT = 0.5;     // a similar word counts at most half as much as the exact word

vector<DocInfo> docs;                   // docs.txt: line number == docId
unordered_map<string, int> lexicon;     // word -> wordId
vector<string> idToWord;                // wordId -> word (to show "also searched as")
unordered_map<int, int> postIdToDocId;  // Stack Exchange post id -> docId (answers find their question)
unordered_set<int> deletedDocs;         // docIds deleted or superseded by an edit (saved in deleted_docs.txt)

BarrelManager barrels(4);
SemanticExpander semantic;
bool semanticLoaded = false;

bool isAdded(const DocInfo& d) { return atoi(d.postId.c_str()) >= ADDED_POST_BASE; }   // added through the UI, has no Stack Exchange page

int countAdded() {
    int n = 0;
    for (int i = 0; i < (int)docs.size(); i++)
        if (isAdded(docs[i]) && !deletedDocs.count(i)) n++;
    return n;
}

bool loadLexicon() {
    ifstream f("lexicon.txt");
    if (!f.is_open()) return false;
    string w; int id;
    while (f >> w >> id) {
        lexicon[w] = id;
        if ((size_t)id >= idToWord.size()) idToWord.resize(id + 1);
        idToWord[id] = w;
    }
    return true;
}

bool loadDocs() {                                     // same columns as index_loader.h::loadDocs
    ifstream f("docs.txt");
    if (!f.is_open()) return false;
    string line;
    while (getline(f, line)) {
        istringstream ls(line);
        string docIdText, type, score, views, parent; DocInfo d;
        getline(ls, docIdText, '\t'); getline(ls, d.postId, '\t'); getline(ls, type, '\t');
        getline(ls, score, '\t');     getline(ls, views, '\t');    getline(ls, d.date, '\t');
        getline(ls, d.tags, '\t');    getline(ls, d.title, '\t');  getline(ls, d.snippet, '\t');
        getline(ls, parent);
        d.postType = atoi(type.c_str()); d.score = atoi(score.c_str());
        d.views = atoi(views.c_str());   d.parentId = atoi(parent.c_str());
        postIdToDocId[atoi(d.postId.c_str())] = (int)docs.size();
        docs.push_back(d);
    }
    return true;
}

void loadDeleted() {
    ifstream f("deleted_docs.txt");
    int id;
    while (f >> id) deletedDocs.insert(id);
}

bool markDeleted(int docId) {
    if (docId < 0 || docId >= (int)docs.size() || !isAdded(docs[docId])) return false;
    if (deletedDocs.insert(docId).second) {
        ofstream f("deleted_docs.txt", ios::app);
        if (f) { f << docId << "\n"; f.flush(); }
    }
    return true;
}


string json(const string& s) {
    string o = "\"";
    for (unsigned char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c < 32 ? ' ' : (char)c; }
    return o + "\"";
}

string tagsJson(const string& tags) {
    string o = "["; stringstream ss(tags); string t; bool first = true;
    while (getline(ss, t, ',')) if (!t.empty()) { o += (first ? "" : ",") + json(t); first = false; }
    return o + "]";
}

struct Hit { int docId; double score; int matched; int exact; };

string search(const string& query, int page, int perPage, const string& type, bool useSemantic) {
    auto t0 = chrono::steady_clock::now();
    int wantType = type == "question" ? 1 : type == "answer" ? 2 : 0;
    int totalDocs = max((int)docs.size(), barrels.totalDocs());

    vector<string> words = tokenize(query);            // unique query words (same as search_engine.h)
    sort(words.begin(), words.end()); words.erase(unique(words.begin(), words.end()), words.end());

    vector<double> text(totalDocs, 0.0); vector<int> matched(totalDocs, 0), exactHits(totalDocs, 0);
    vector<int> candidates; vector<string> unknown, terms = words;
    string expanded = "[";
    int slots = 0;                                     // query words we know something about

    for (const string& w : words) {
        auto lex = lexicon.find(w);
        int exactId = lex == lexicon.end() ? -1 : lex->second;
        static const vector<SimilarWord> none;
        const vector<SimilarWord>& similar = useSemantic ? semantic.getSimilar(w) : none;
        if (exactId < 0 && similar.empty()) { unknown.push_back(w); continue; }   // nobody knows this word: ignore it
        slots++;

        // best score of every document for THIS query word: the exact word or its best similar word
        unordered_map<int, pair<double, bool>> best;
        auto addWord = [&](int wordId, double factor, bool exact) {
            vector<Posting> postings = barrels.getPostings(wordId);          // <- read from the barrels
            if (postings.empty()) return;
            double rarity = calculateRarity(totalDocs, (int)postings.size()); // <- scoring from ranking.h
            for (const Posting& p : postings) {
                if (p.docId < 0 || p.docId >= (int)docs.size() || deletedDocs.count(p.docId)) continue;
                if (wantType && docs[p.docId].postType != wantType) continue;
                double s = calculateWordScore(p, rarity) * factor;
                auto it = best.find(p.docId);
                if (exact) best[p.docId] = {s, true};
                else if (it == best.end()) best[p.docId] = {s, false};
                else if (!it->second.second && s > it->second.first) it->second.first = s;
            }
        };
        if (exactId >= 0) addWord(exactId, 1.0, true);

        string names;                                   // for the "also searched as" line in the UI
        for (const SimilarWord& sw : similar) {
            if (sw.wordId == exactId || sw.wordId < 0 || (size_t)sw.wordId >= idToWord.size()) continue;
            addWord(sw.wordId, sw.similarity * SEMANTIC_WEIGHT, false);
            names += (names.empty() ? "" : ",") + json(idToWord[sw.wordId]);
            terms.push_back(idToWord[sw.wordId]);
        }
        if (!names.empty()) expanded += string(expanded.size() > 1 ? "," : "") + "{\"word\":" + json(w) + ",\"similar\":[" + names + "]}";

        for (auto& entry : best) {
            int d = entry.first;
            if (matched[d] == 0) candidates.push_back(d);
            matched[d]++; text[d] += entry.second.first; exactHits[d] += entry.second.second ? 1 : 0;
        }
    }
    expanded += "]";

    vector<Hit> hits; hits.reserve(candidates.size());
    for (int d : candidates) hits.push_back({d, text[d] + calculateMetadataScore(docs[d]), matched[d], exactHits[d]});
    sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {   // more query words first, then more EXACT words, then score
        if (a.matched != b.matched) return a.matched > b.matched;
        if (a.exact != b.exact) return a.exact > b.exact;
        return a.score > b.score;
    });

    int total = hits.size(), pages = max(1, (total + perPage - 1) / perPage);
    string results = "[";
    for (int i = (page - 1) * perPage; i < total && i < page * perPage; i++) {
        const DocInfo& d = docs[hits[i].docId];
        string title = d.title, tags = d.tags;
        if (d.postType == 2) {                          // answers have no title: borrow the question's
            auto parent = postIdToDocId.find(d.parentId);
            if (parent != postIdToDocId.end()) { title = docs[parent->second].title; if (tags.empty()) tags = docs[parent->second].tags; }
            else title = d.title.empty() ? "Answer " + d.postId : d.title;
        }
        double sc = std::isfinite(hits[i].score) ? hits[i].score : 0.0;
        char num[64]; snprintf(num, sizeof num, "%.2f", sc);

             results += string(i == (page - 1) * perPage ? "" : ",") + "{\"id\":" + to_string(hits[i].docId)
            + ",\"postId\":" + d.postId + ",\"parentId\":" + to_string(d.parentId)
            + ",\"type\":\"" + (d.postType == 1 ? "question" : "answer") + "\",\"title\":" + json(title)
            + ",\"snippet\":" + json(d.snippet) + ",\"tags\":" + tagsJson(tags) + ",\"score\":" + to_string(d.score)
            + ",\"views\":" + to_string(d.views) + ",\"date\":" + json(d.date.substr(0, 10))
            + ",\"url\":" + json(isAdded(d) ? "" : getPostUrl(d)) + ",\"added\":" + (isAdded(d) ? "true" : "false") + ",\"relevance\":" + num
            + ",\"matched\":\"" + to_string(hits[i].matched) + "/" + to_string(slots) + "\"}";

    }
    results += "]";

    string termsJson = "["; for (size_t i = 0; i < terms.size(); i++) termsJson += (i ? "," : "") + json(terms[i]); termsJson += "]";
    string unknownJson = "["; for (size_t i = 0; i < unknown.size(); i++) unknownJson += (i ? "," : "") + json(unknown[i]); unknownJson += "]";
    char ms[32]; snprintf(ms, sizeof ms, "%.1f", chrono::duration<double, milli>(chrono::steady_clock::now() - t0).count());
    return "{\"query\":" + json(query) + ",\"terms\":" + termsJson + ",\"total\":" + to_string(total) + ",\"page\":" + to_string(page)
         + ",\"pages\":" + to_string(pages) + ",\"results\":" + results + ",\"expanded\":" + expanded
         + ",\"unknown\":" + unknownJson + ",\"semantic\":" + (useSemantic ? "true" : "false") + ",\"took_ms\":" + ms + "}";
}


// add<TAB>title<TAB>body<TAB>tags<TAB>type<TAB>parentId : dynamic content addition.
// Follows the order barrels.h asks for: lexicon -> forward index -> docs, THEN barrels.addDocument (delta index).
// Searches see the new document immediately; the generated files are appended to, so it survives a restart.
string addDocument(string title, string body, string tags, string typeText, string parentIdText = "0") {
    auto trim = [](const string& x) { size_t a = x.find_first_not_of(" \t\r\n"), b = x.find_last_not_of(" \t\r\n"); return a == string::npos ? string() : x.substr(a, b - a + 1); };
    auto fail = [](const string& why) { return "{\"ok\":false,\"error\":" + json(why) + "}"; };
    title = trim(title); body = trim(body);
    for (char& c : typeText) c = (char)tolower((unsigned char)c);
    int postType = typeText == "answer" ? 2 : 1;

    int parentId = (postType == 2) ? atoi(trim(parentIdText).c_str()) : 0;
    if (parentId > 0) {
        auto it = postIdToDocId.find(parentId);
        if (it == postIdToDocId.end()) return fail("Parent question not found.");
        if (docs[it->second].postType != 1) return fail("Parent post is not a question.");
        if (title.empty()) title = docs[it->second].title;
        if (trim(tags).empty()) tags = docs[it->second].tags;
    }

    if (title.empty() || body.empty()) return fail("Title and body are required.");

    string tagList;                                   // "Sci-Fi, time travel" -> "sci-fi,time-travel" (the shape docs.txt uses)
    stringstream ts(tags); string tag;
    while (getline(ts, tag, ',')) {
        tag = trim(tag); if (tag.empty()) continue;
        for (char& c : tag) c = c == ' ' ? '-' : (char)tolower((unsigned char)c);
        tagList += (tagList.empty() ? "" : ",") + tag;
    }
    vector<string> titleTokens = tokenize(title + " " + tagList), bodyTokens = tokenize(body);   // same split as build_forward_index
    if (titleTokens.empty() && bodyTokens.empty()) return fail("The text has no searchable words.");

    ofstream lexOut("lexicon.txt", ios::app), fwdOut("forward_index.txt", ios::app), docsOut("docs.txt", ios::app);
    if (!lexOut || !fwdOut || !docsOut) return fail("Cannot write to the data folder.");

    int docId = (int)docs.size(), newWords = 0;
    auto idFor = [&](const string& w) {               // existing word id, or a new lexicon entry
        auto it = lexicon.find(w);
        if (it != lexicon.end()) return it->second;
        int id = (int)idToWord.size();
        lexicon[w] = id; idToWord.push_back(w); lexOut << w << " " << id << "\n"; newWords++;
        return id;
    };
    unordered_map<int, DocWord> counts;
    for (const string& w : titleTokens) { int id = idFor(w); DocWord& d = counts[id]; d.wordId = id; d.frequency++; d.inTitle = 1; }
    for (const string& w : bodyTokens)  { int id = idFor(w); DocWord& d = counts[id]; d.wordId = id; d.frequency++; }
    vector<DocWord> words;
    for (auto& entry : counts) words.push_back(entry.second);

    fwdOut << docId;                                  // forward_index.txt:  docId wordId:frequency:inTitle ...
    for (const DocWord& w : words) fwdOut << " " << w.wordId << ":" << w.frequency << ":" << w.inTitle;
    fwdOut << "\n";

    DocInfo d;                                        // docs.txt: docId postId type score views date tags title snippet parentId
    d.postId = to_string(ADDED_POST_BASE + docId); d.postType = postType; d.score = 0; d.views = 0; d.parentId = parentId;
    char date[32]; time_t now = time(nullptr); strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S.000", gmtime(&now));
    d.date = date; d.tags = tagList; d.title = makeOneLine(title); d.snippet = makeOneLine(body.substr(0, 200));
    docsOut << docId << "\t" << d.postId << "\t" << d.postType << "\t0\t0\t" << d.date << "\t" << d.tags << "\t" << d.title << "\t" << d.snippet << "\t" << d.parentId << "\n";
    lexOut.flush(); fwdOut.flush(); docsOut.flush();

    postIdToDocId[atoi(d.postId.c_str())] = docId;
    docs.push_back(d);
    barrels.addDocument(docId, words);                // postings go to the delta index (RAM + delta_index.txt)
    return "{\"ok\":true,\"docId\":" + to_string(docId) + ",\"postId\":" + d.postId + ",\"parentId\":" + to_string(d.parentId) + ",\"title\":" + json(d.title)
         + ",\"type\":\"" + (postType == 1 ? "question" : "answer") + "\",\"words\":" + to_string(words.size()) + ",\"newWords\":" + to_string(newWords) + "}";
}

string deleteDocument(const string& docIdText) {
    int docId = atoi(docIdText.c_str());
    if (docId < 0 || docId >= (int)docs.size()) return "{\"ok\":false,\"error\":\"Document not found.\"}";
    if (!isAdded(docs[docId])) return "{\"ok\":false,\"error\":\"Original dataset posts cannot be deleted.\"}";
    markDeleted(docId);
    return "{\"ok\":true,\"docId\":" + to_string(docId) + "}";
}

string editDocument(const string& docIdText, string title, string body, string tags, string typeText) {
    int oldId = atoi(docIdText.c_str());
    if (oldId < 0 || oldId >= (int)docs.size() || deletedDocs.count(oldId))
        return "{\"ok\":false,\"error\":\"Document not found.\"}";
    if (!isAdded(docs[oldId]))
        return "{\"ok\":false,\"error\":\"Original dataset posts cannot be edited.\"}";

    int oldPostId = atoi(docs[oldId].postId.c_str());
    string parentIdStr = to_string(docs[oldId].parentId);
    string res = addDocument(title, body, tags, typeText, parentIdStr);
    if (res.find("\"ok\":true") != string::npos) {
        markDeleted(oldId);
        int newDocId = (int)docs.size() - 1;
        // Re-point any existing answers from the old question postId to the newly edited question's postId
        int newPostId = atoi(docs[newDocId].postId.c_str());
        for (DocInfo& d : docs) {
            if (d.parentId == oldPostId) d.parentId = newPostId;
        }
    }
    return res;
}

// ---------------------------------------------------------------------------------------------------------
// DATA CHECKS. The most common reason for "wrong results" is that the generated files do not belong together
// (e.g. lexicon.txt from one run, barrels from another, or an old delta_index.txt left over from a demo).
// Every posting flagged inTitle=1 MUST be a word of that document's title or tags, so we can verify the files.
// ---------------------------------------------------------------------------------------------------------
bool titleHasWord(int docId, const string& word) {
    if (docId < 0 || docId >= (int)docs.size()) return false;
    vector<string> t = tokenize(docs[docId].title + " " + docs[docId].tags);
    return find(t.begin(), t.end(), word) != t.end();
}

string dataMessage;     // empty = all good
bool dataOk = true;

void selfCheck() {
    int checked = 0, bad = 0;
    size_t step = max<size_t>(1, idToWord.size() / 500);              // ~500 words spread over the whole lexicon
    for (size_t id = 0; id < idToWord.size(); id += step) {
        if (idToWord[id].empty()) continue;
        vector<Posting> ps = barrels.getPostings((int)id);
        for (size_t k = 0; k < ps.size() && k < 8; k++) {
            checked++;
            bool broken = ps[k].frequency <= 0 || ps[k].docId < 0 || ps[k].docId >= (int)docs.size()
                          || (ps[k].inTitle == 1 && !titleHasWord(ps[k].docId, idToWord[id]));
            if (broken) bad++;
        }
    }
    ifstream delta("delta_index.txt");
    bool hasDelta = delta.is_open() && delta.peek() != ifstream::traits_type::eof();
    if (checked > 0 && bad * 20 > checked) {
        dataOk = false;
        dataMessage = to_string(bad) + " of " + to_string(checked) + " sampled postings do not match docs.txt/lexicon.txt. "
                      "The generated files are out of sync: delete barrel_*, barrels_meta.txt, delta_index.txt, similar_words.txt "
                      "and rebuild everything in order (forward, inverted, barrels, semantic).";
    } else if (hasDelta && countAdded() == 0) {
        dataMessage = "delta_index.txt has postings but docs.txt contains no added documents: it is a leftover from an old run. Delete it.";
    }
    if (countAdded() > 0) cerr << countAdded() << " document(s) added through the UI are included." << endl;
    cerr << "Self-check: " << checked << " postings sampled, " << bad << " bad. "
         << (dataOk ? "OK" : "DATA OUT OF SYNC") << (dataMessage.empty() ? "" : " | " + dataMessage) << endl;
}

// debug<TAB>word : what the engine knows about one word (used by /api/debug?w=...)
string debugWord(const string& w) {
    auto it = lexicon.find(w);
    string o = "{\"word\":" + json(w) + ",\"inLexicon\":" + (it != lexicon.end() ? "true" : "false");
    if (it != lexicon.end()) {
        int id = it->second;
        vector<Posting> ps = barrels.getPostings(id);
        o += ",\"wordId\":" + to_string(id) + ",\"docFreq\":" + to_string(barrels.getDocFreq(id)) + ",\"postings\":" + to_string(ps.size()) + ",\"sample\":[";
        for (size_t k = 0; k < ps.size() && k < 5; k++) {
            int d = ps[k].docId; bool ok = d >= 0 && d < (int)docs.size();
            o += string(k ? "," : "") + "{\"docId\":" + to_string(d) + ",\"freq\":" + to_string(ps[k].frequency) + ",\"inTitle\":" + to_string(ps[k].inTitle)
               + ",\"title\":" + json(ok ? docs[d].title : "(docId outside docs.txt)")
               + ",\"titleCheck\":" + (ps[k].inTitle == 1 ? (titleHasWord(d, w) ? "\"ok\"" : "\"MISMATCH\"") : "\"n/a\"") + "}";
        }
        o += "]";
    }
    const vector<SimilarWord>& sim = semantic.getSimilar(w);
    o += ",\"similar\":[";
    for (size_t k = 0; k < sim.size(); k++)
        o += string(k ? "," : "") + json(sim[k].wordId >= 0 && (size_t)sim[k].wordId < idToWord.size() ? idToWord[sim[k].wordId] : "?");
    return o + "]}";
}

int main(int argc, char** argv) {
    if (argc < 2 || CHDIR(argv[1]) != 0) {            // barrels.h reads barrel_N.txt from the current folder
        cerr << "Usage: search_bridge <folder with the generated files>" << endl;
        return 1;
    }
    if (!loadLexicon() || !loadDocs()) { cerr << "lexicon.txt / docs.txt not found. Run build_forward first." << endl; return 1; }
    loadDeleted();
    if (!barrels.init()) { cerr << "barrels_meta.txt not found. Run build_inverted and build_barrels first." << endl; return 1; }
    semanticLoaded = semantic.load();
    if (!semanticLoaded) cerr << "similar_words.txt not found: semantic search is OFF (run build_semantic)." << endl;
    cerr << "Loaded " << docs.size() << " docs, " << lexicon.size() << " words, semantic words: " << semantic.size() << endl;
    selfCheck();
    cout << "READY" << endl;

    string line;
    while (getline(cin, line)) {
        vector<string> f; stringstream ss(line); string cell;
        while (getline(ss, cell, '\t')) f.push_back(cell);
        f.resize(max<size_t>(f.size(), 6));
        if (f[0] == "stats")
            cout << "{\"documents\":" << docs.size() << ",\"words\":" << lexicon.size() << ",\"semantic\":" << (semanticLoaded ? "true" : "false")
                 << ",\"addedDocs\":" << countAdded() << ",\"dataOk\":" << (dataOk ? "true" : "false") << ",\"dataMessage\":" << json(dataMessage) << "}" << endl;
        else if (f[0] == "add")
            cout << addDocument(f[1], f[2], f[3], f[4], f[5]) << endl;
        else if (f[0] == "edit")
            cout << editDocument(f[1], f[2], f[3], f[4], f[5]) << endl;
        else if (f[0] == "delete")
            cout << deleteDocument(f[1]) << endl;
        else if (f[0] == "debug")
            cout << debugWord(f[1]) << endl;
        else if (f[0] == "search")
            cout << search(f[1], max(1, atoi(f[2].c_str())), max(1, atoi(f[3].c_str())), f[4], f[5] == "1" && semanticLoaded) << endl;
        else cout << "{\"error\":\"unknown request\"}" << endl;
    }
}

