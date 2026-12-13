// Build: g++ -O2 -std=c++17 autocomplete.cpp -o autocomplete
// Run:   ./autocomplete ./data      prints READY, then answers each input line with one line of JSON.
//
// Three kinds of suggestion:
//   word  - finish the last word, ranked by how often it appears in posts that also contain the earlier words
//   title - popular question titles containing the typed words
//   fix   - "did you mean": close spellings when no word starts with what was typed
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
using namespace std;

struct Doc { bool question; int score; long long views; string title; };
struct Sugg { string text, word, kind; long long count; bool fuzzy; };

int N;                                // number of documents
vector<Doc> docs;                     // docs.txt: line number == docId
map<string, vector<int>> postings;    // inverted index: word -> sorted docIds containing it
map<string, vector<int>> titleWords;  // word -> question docIds whose TITLE contains it

// lowercase words made of letters and digits
vector<string> tokenize(const string& text) {
    vector<string> out; string cur;
    for (char c : text + " ") {
        if (isalnum((unsigned char)c)) cur += (char)tolower(c);
        else { if (!cur.empty() && cur.size() <= 30) out.push_back(cur); cur.clear(); }
    }
    return out;
}

void load(const string& dir) {
    string line, cell, w; int id;
    ifstream docFile(dir + "/docs.txt");               // columns: ?, postId, type, score, views, date, tags, title, ...
    while (getline(docFile, line)) {
        vector<string> c; stringstream ss(line);
        while (getline(ss, cell, '\t')) c.push_back(cell);
        c.resize(max<size_t>(c.size(), 10));
        docs.push_back({c[2] == "1", atoi(c[3].c_str()), atoll(c[4].c_str()), c[7]});
    }
    N = docs.size();

    vector<string> idToWord;                           // lexicon.txt: "word id"
    ifstream lexFile(dir + "/lexicon.txt");
    while (lexFile >> w >> id) { if ((size_t)id >= idToWord.size()) idToWord.resize(id + 1); idToWord[id] = w; }

    ifstream fwdFile(dir + "/forward_index.txt");      // "doc word:freq:inTitle word:freq:inTitle ..."
    while (getline(fwdFile, line)) {
        stringstream ss(line); int doc; string item;
        if (!(ss >> doc) || doc < 0 || doc >= N) continue;
        while (ss >> item) { size_t wid = atoi(item.c_str()); if (wid < idToWord.size() && !idToWord[wid].empty()) postings[idToWord[wid]].push_back(doc); }
    }
    for (auto& [word, list] : postings) { sort(list.begin(), list.end()); list.erase(unique(list.begin(), list.end()), list.end()); }

    for (int i = 0; i < N; i++) {                      // index the words of every question title
        if (!docs[i].question) continue;
        auto t = tokenize(docs[i].title);
        sort(t.begin(), t.end()); t.erase(unique(t.begin(), t.end()), t.end());
        for (auto& x : t) titleWords[x].push_back(i);
    }
}

// docs that appear in ALL the given lists (each list is sorted)
vector<int> intersectAll(vector<const vector<int>*> lists) {
    sort(lists.begin(), lists.end(), [](auto a, auto b) { return a->size() < b->size(); });
    vector<int> r = *lists[0], tmp;
    for (size_t i = 1; i < lists.size() && !r.empty(); i++) {
        tmp.clear(); set_intersection(r.begin(), r.end(), lists[i]->begin(), lists[i]->end(), back_inserter(tmp)); r.swap(tmp);
    }
    return r;
}

// entries of an ordered map whose key starts with `prefix`
template <class M> vector<typename M::const_iterator> withPrefix(const M& m, const string& prefix) {
    vector<typename M::const_iterator> out;
    for (auto it = m.lower_bound(prefix); it != m.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it) out.push_back(it);
    return out;
}

// words worth suggesting that start with `prefix`, as (frequency, word); skips typos (seen once) and bare numbers
vector<pair<int, string>> vocabWithPrefix(const string& prefix) {
    vector<pair<int, string>> out;
    for (auto it : withPrefix(postings, prefix)) {
        const string& w = it->first;
        if (it->second.size() >= 2 && w.size() >= 2 && !all_of(w.begin(), w.end(), ::isdigit)) out.push_back({(int)it->second.size(), w});
    }
    return out;
}

vector<Sugg> completeWords(vector<pair<int, string>> cands, const string& prefix, const string& head, const vector<string>& ctx) {
    cands.erase(remove_if(cands.begin(), cands.end(), [&](auto& c) { return c.second == prefix; }), cands.end());
    sort(cands.rbegin(), cands.rend());                // most frequent first
    if (cands.size() > 60) cands.resize(60);

    vector<const vector<int>*> lists;                  // posts containing all the earlier words (ignoring very common ones)
    for (auto& t : ctx) { auto it = postings.find(t); if (it != postings.end() && it->second.size() <= 0.4 * N) lists.push_back(&it->second); }
    if (!lists.empty()) {                              // re-rank by co-occurrence with those words
        vector<char> inContext(N, 0); vector<pair<int, string>> scored;
        for (int d : intersectAll(lists)) inContext[d] = 1;
        for (auto& [df, w] : cands) { int n = 0; for (int d : postings[w]) n += inContext[d]; if (n) scored.push_back({n, w}); }
        if (!scored.empty()) { cands = scored; sort(cands.rbegin(), cands.rend()); }
    }
    vector<Sugg> out;
    for (size_t i = 0; i < cands.size() && i < 5; i++) out.push_back({head + cands[i].second, cands[i].second, "word", cands[i].first, false});
    return out;
}

vector<Sugg> titles(const vector<string>& ctx, const string& prefix) {
    if (ctx.empty() && prefix.size() < 3) return {};
    vector<int> hits;                                  // questions with a title word starting with the prefix...
    for (auto it : withPrefix(titleWords, prefix)) hits.insert(hits.end(), it->second.begin(), it->second.end());
    sort(hits.begin(), hits.end()); hits.erase(unique(hits.begin(), hits.end()), hits.end());
    if (hits.empty()) return {};
    vector<const vector<int>*> lists = {&hits};        // ...that also contain every earlier word
    for (auto& t : ctx) { auto it = titleWords.find(t); if (it == titleWords.end()) return {}; lists.push_back(&it->second); }
    hits = intersectAll(lists);

    auto rank = [](int i) { return log1p((double)max(docs[i].score, 0)) * 2 + log1p((double)docs[i].views) * 0.5; };
    sort(hits.begin(), hits.end(), [&](int a, int b) { return rank(a) > rank(b); });
    vector<Sugg> out;
    for (size_t i = 0; i < hits.size() && i < 3; i++) out.push_back({docs[hits[i]].title, "", "title", docs[hits[i]].score, false});
    return out;
}

// edit distance where swapping two neighbouring letters counts as one typo
int typos(const string& a, const string& b) {
    vector<vector<int>> d(a.size() + 1, vector<int>(b.size() + 1));
    for (size_t i = 0; i <= a.size(); i++) d[i][0] = i;
    for (size_t j = 0; j <= b.size(); j++) d[0][j] = j;
    for (size_t i = 1; i <= a.size(); i++)
        for (size_t j = 1; j <= b.size(); j++) {
            d[i][j] = min({d[i-1][j] + 1, d[i][j-1] + 1, d[i-1][j-1] + (a[i-1] != b[j-1])});
            if (i > 1 && j > 1 && a[i-1] == b[j-2] && a[i-2] == b[j-1]) d[i][j] = min(d[i][j], d[i-2][j-2] + 1);
        }
    return d[a.size()][b.size()];
}

// "did you mean": words with the same first letter that are 1-2 typos away from what was typed
vector<Sugg> spellFix(const string& token, const string& head) {
    int maxTypos = token.size() < 7 ? 1 : 2;
    vector<tuple<int, int, string>> found;             // (typos, -frequency, word)
    for (auto it : withPrefix(postings, token.substr(0, 1))) {
        const string& w = it->first;
        if (it->second.size() < 2 || w.size() + maxTypos < token.size()) continue;
        int d = min(typos(token, w.substr(0, token.size())), typos(token, w.substr(0, token.size() + 1)));
        if (d <= maxTypos) found.push_back({d, -(int)it->second.size(), w});
    }
    sort(found.begin(), found.end());
    vector<Sugg> out;
    for (size_t i = 0; i < found.size() && i < 4; i++) out.push_back({head + get<2>(found[i]), get<2>(found[i]), "word", -get<1>(found[i]), true});
    return out;
}

vector<Sugg> suggest(const string& text) {
    size_t s = text.size();                            // split into "earlier words" + the word being typed
    while (s > 0 && isalnum((unsigned char)text[s - 1])) s--;
    auto last = tokenize(text.substr(s));
    if (s == text.size() || last.empty()) return {};
    string prefix = last[0], head = text.substr(0, s);
    vector<string> ctx = tokenize(head);
    if (ctx.size() > 5) ctx.erase(ctx.begin(), ctx.end() - 5);
    sort(ctx.begin(), ctx.end()); ctx.erase(unique(ctx.begin(), ctx.end()), ctx.end());

    auto cands = vocabWithPrefix(prefix);
    vector<Sugg> out = completeWords(cands, prefix, head, ctx);
    if (cands.empty() && prefix.size() >= 3) out = spellFix(prefix, head);
    for (auto& t : titles(ctx, prefix)) out.push_back(t);
    if (out.size() > 8) out.resize(8);
    return out;
}

string json(const string& s) {                         // quote + escape a string for JSON
    string o = "\"";
    for (unsigned char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c < 32 ? ' ' : (char)c; }
    return o + "\"";
}

int main(int argc, char** argv) {
    load(argc > 1 ? argv[1] : "data");
    cout << "READY" << endl;
    string line;
    while (getline(cin, line)) {
        string out = "{\"suggestions\":["; bool first = true;
        for (auto& s : suggest(line)) {
            out += string(first ? "" : ",") + "{\"text\":" + json(s.text) + ",\"word\":" + json(s.word) + ",\"count\":" + to_string(s.count)
                 + ",\"kind\":\"" + s.kind + "\",\"fuzzy\":" + (s.fuzzy ? "true" : "false") + "}";
            first = false;
        }
        cout << out << "]}" << endl;
    }
}
