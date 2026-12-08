struct Autocompleter {
    int N = 0;
    unordered_map<string, int> lexicon;            // word -> wordId
    vector<vector<int>> inverted;                  // wordId -> sorted docIds
    vector<Doc> docs;                              // docs.txt line number == docId
    vector<string> vocab; vector<int> vocabDf;     // sorted autocomplete vocabulary + document frequency
    unordered_map<string, vector<int>> titleInv;   // word -> question docIds whose title has it
    vector<string> titleVocab;
    unordered_map<char, vector<string>> byLetter;  // common words per first letter (spell fixes)
    unordered_map<string, vector<string>> fuzzyCache;
    vector<unsigned char> mark;

    void load(const string& dir) {
        auto path = [&](const char* n) { return dir + "/" + n; };
        string line;

        // docs.txt  (tab separated: ?, postId, type, score, views, date, tags, title, snippet, parentId)
        { ifstream f(path("docs.txt")); if (!f) { cerr << "cannot open docs.txt\n"; exit(1); }
          while (getline(f, line)) {
              vector<string> c; size_t s = 0;
              while (true) { size_t t = line.find('\t', s); if (t == string::npos) { c.push_back(line.substr(s)); break; } c.push_back(line.substr(s, t - s)); s = t + 1; }
              c.resize(max<size_t>(c.size(), 10));
              Doc d; d.question = (c[2] == "1"); d.score = atoi(c[3].c_str()); d.views = atoll(c[4].c_str()); d.title = c[7];
              docs.push_back(move(d));
          } }
        N = docs.size(); mark.assign(N, 0);

        // lexicon.txt  (word id)
        int maxId = -1; vector<pair<string, int>> words;
        { ifstream f(path("lexicon.txt")); if (!f) { cerr << "cannot open lexicon.txt\n"; exit(1); }
          while (getline(f, line)) {
              size_t sp = line.find_first_of(" \t"); if (sp == string::npos) continue;
              string w = line.substr(0, sp); int id = atoi(line.c_str() + sp + 1);
              lexicon[w] = id; words.push_back({w, id}); maxId = max(maxId, id);
          } }
        inverted.assign(maxId + 1, {});

        // forward_index.txt  ("doc w:freq:inTitle w:freq:inTitle ...") -> inverted lists of docIds
        { ifstream f(path("forward_index.txt")); if (!f) { cerr << "cannot open forward_index.txt\n"; exit(1); }
          while (getline(f, line)) {
              const char* p = line.c_str(); char* e;
              long doc = strtol(p, &e, 10); if (e == p) continue; p = e;
              while (*p) {
                  while (*p == ' ' || *p == '\t') p++;
                  if (!*p) break;
                  long w = strtol(p, &e, 10); if (e == p) break; p = e;
                  if (*p == ':') { p++; strtol(p, &e, 10); p = e; }
                  if (*p == ':') { p++; strtol(p, &e, 10); p = e; }
                  if (w >= 0 && w < (long)inverted.size() && doc >= 0 && doc < N) inverted[w].push_back((int)doc);
              }
          } }
        for (auto& l : inverted) { sort(l.begin(), l.end()); l.erase(unique(l.begin(), l.end()), l.end()); }

        // autocomplete vocabulary: skip typos (df<2), 1-letter words and bare numbers
        vector<pair<string, int>> v;
        for (auto& [w, id] : words) {
            int n = inverted[id].size();
            bool digits = all_of(w.begin(), w.end(), [](char c) { return c >= '0' && c <= '9'; });
            if (n >= 2 && w.size() >= 2 && !digits) v.push_back({w, n});
        }
        sort(v.begin(), v.end());
        for (auto& [w, n] : v) { vocab.push_back(w); vocabDf.push_back(n); }

        // question-title index
        for (int i = 0; i < N; i++) {
            if (!docs[i].question || docs[i].title.empty()) continue;
            auto toks = tokenize(docs[i].title);
            sort(toks.begin(), toks.end()); toks.erase(unique(toks.begin(), toks.end()), toks.end());
            for (auto& t : toks) titleInv[t].push_back(i);
        }
        for (auto& kv : titleInv) titleVocab.push_back(kv.first);
        sort(titleVocab.begin(), titleVocab.end());

        // most common words per first letter
        unordered_map<char, vector<int>> idx;
        for (size_t i = 0; i < vocab.size(); i++) idx[vocab[i][0]].push_back(i);
        for (auto& [ch, ids] : idx) {
            sort(ids.begin(), ids.end(), [&](int a, int b) { return vocabDf[a] > vocabDf[b]; });
            if (ids.size() > FUZZY_POOL) ids.resize(FUZZY_POOL);
            for (int i : ids) byLetter[ch].push_back(vocab[i]);
        }
        cerr << "Loaded " << N << " docs, " << lexicon.size() << " words, vocab " << vocab.size() << "\n";
    }

    // [lo, hi) range of sorted `v` whose entries start with `prefix`
    static pair<size_t, size_t> range(const vector<string>& v, const string& prefix) {
        size_t lo = lower_bound(v.begin(), v.end(), prefix) - v.begin();
        size_t hi = lower_bound(v.begin(), v.end(), prefix + '\x7f') - v.begin();
        return {lo, hi};
    }

    // docs containing every non-stopword in `terms`; false if there is no usable context
    bool contextDocs(const vector<string>& terms, vector<int>& out) {
        vector<const vector<int>*> lists;
        for (auto& t : terms) {
            auto it = lexicon.find(t); if (it == lexicon.end()) continue;
            const auto& l = inverted[it->second];
            if (!l.empty() && l.size() <= STOP_RATIO * N) lists.push_back(&l);
        }
        if (lists.empty()) return false;
        sort(lists.begin(), lists.end(), [](auto a, auto b) { return a->size() < b->size(); });
        out = *lists[0];
        for (size_t i = 1; i < lists.size() && !out.empty(); i++) {
            vector<int> tmp; set_intersection(out.begin(), out.end(), lists[i]->begin(), lists[i]->end(), back_inserter(tmp));
            out.swap(tmp);
        }
        return true;
    }

    vector<Sugg> completeWords(const string& prefix, const string& head, const vector<string>& ctx, int limit) {
        auto [lo, hi] = range(vocab, prefix);
        vector<int> cands;
        for (size_t i = lo; i < hi; i++) if (vocab[i] != prefix) cands.push_back(i);
        if (cands.empty()) return {};
        size_t keep = min<size_t>(60, cands.size());
        partial_sort(cands.begin(), cands.begin() + keep, cands.end(), [&](int a, int b) { return vocabDf[a] > vocabDf[b]; });
        cands.resize(keep);

        vector<Sugg> out; vector<int> docsCtx;
        if (contextDocs(ctx, docsCtx) && !docsCtx.empty()) {
            for (int d : docsCtx) mark[d] = 1;
            vector<pair<int, int>> scored;                       // (co-occurrence count, vocab index)
            for (int i : cands) {
                int n = 0; for (int d : inverted[lexicon[vocab[i]]]) n += mark[d];
                if (n) scored.push_back({n, i});
            }
            for (int d : docsCtx) mark[d] = 0;
            if (!scored.empty()) {
                size_t k = min<size_t>(limit, scored.size());
                partial_sort(scored.begin(), scored.begin() + k, scored.end(), [&](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : vocab[a.second] < vocab[b.second]; });
                for (size_t j = 0; j < k; j++) out.push_back({head + vocab[scored[j].second], vocab[scored[j].second], "word", scored[j].first, false});
                return out;
            }
        }
        // no usable context: plain document frequency
        for (size_t j = 0; j < cands.size() && (int)j < limit; j++) out.push_back({head + vocab[cands[j]], vocab[cands[j]], "word", vocabDf[cands[j]], false});
        return out;
    }

    vector<Sugg> titles(const vector<string>& ctx, const string& prefix, int limit) {
        if (ctx.empty() && prefix.size() < 3) return {};
        vector<int> base; bool haveBase = false;
        if (!ctx.empty()) {
            vector<const vector<int>*> lists;
            for (auto& t : ctx) { auto it = titleInv.find(t); if (it == titleInv.end()) return {}; lists.push_back(&it->second); }
            sort(lists.begin(), lists.end(), [](auto a, auto b) { return a->size() < b->size(); });
            base = *lists[0]; haveBase = true;
            for (size_t i = 1; i < lists.size(); i++) {
                vector<int> tmp; set_intersection(base.begin(), base.end(), lists[i]->begin(), lists[i]->end(), back_inserter(tmp)); base.swap(tmp);
            }
            if (base.empty()) return {};
        }
        auto [lo, hi] = range(titleVocab, prefix);
        vector<const vector<int>*> wl;
        for (size_t i = lo; i < hi; i++) wl.push_back(&titleInv[titleVocab[i]]);
        if (wl.empty()) return {};
        size_t keep = min<size_t>(100, wl.size());
        partial_sort(wl.begin(), wl.begin() + keep, wl.end(), [](auto a, auto b) { return a->size() > b->size(); });
        vector<int> hits;
        for (size_t i = 0; i < keep; i++) hits.insert(hits.end(), wl[i]->begin(), wl[i]->end());
        sort(hits.begin(), hits.end()); hits.erase(unique(hits.begin(), hits.end()), hits.end());
        if (haveBase) { vector<int> tmp; set_intersection(hits.begin(), hits.end(), base.begin(), base.end(), back_inserter(tmp)); hits.swap(tmp); }
        if (hits.empty()) return {};

        auto rank = [&](int i) { return log1p((double)max(docs[i].score, 0)) * 2 + log1p((double)docs[i].views) * 0.5; };
        size_t k = min<size_t>(limit, hits.size());
        partial_sort(hits.begin(), hits.begin() + k, hits.end(), [&](int a, int b) { return rank(a) > rank(b); });
        vector<Sugg> out;
        for (size_t j = 0; j < k; j++) out.push_back({docs[hits[j]].title, "", "title", docs[hits[j]].score, false});
        return out;
    }

    const vector<string>& fuzzyWords(const string& token) {
        auto hit = fuzzyCache.find(token); if (hit != fuzzyCache.end()) return hit->second;
        int maxD = token.size() < 7 ? 1 : 2;
        vector<tuple<int, int, string>> found;                   // (distance, -df, word)
        auto it = byLetter.find(token[0]);
        if (it != byLetter.end())
            for (auto& w : it->second) {
                if ((int)w.size() < (int)token.size() - maxD) continue;
                int d = min(osa(token, w.substr(0, token.size()), maxD), osa(token, w.substr(0, token.size() + 1), maxD));
                if (d <= maxD) found.push_back({d, -vocabDf[lower_bound(vocab.begin(), vocab.end(), w) - vocab.begin()], w});
            }
        sort(found.begin(), found.end());
        vector<string> out;
        for (size_t i = 0; i < found.size() && i < 8; i++) out.push_back(get<2>(found[i]));
        if (fuzzyCache.size() > 4096) fuzzyCache.clear();
        return fuzzyCache[token] = out;
    }

    vector<Sugg> suggest(const string& text, int limit = 8) {
        size_t e = text.size(), s = e;
        while (s > 0 && isAlnum(text[s - 1])) s--;
        if (s == e) return {};
        string prefix = lower(text.substr(s)), head = text.substr(0, s);
        auto toks = tokenize(head); vector<string> ctx;
        for (auto& t : toks) if (find(ctx.begin(), ctx.end(), t) == ctx.end()) ctx.push_back(t);
        if (ctx.size() > 5) ctx.erase(ctx.begin(), ctx.end() - 5);

        vector<Sugg> out = completeWords(prefix, head, ctx, 5);
        if (out.empty()) {
            auto [lo, hi] = range(vocab, prefix);
            if (lo == hi && prefix.size() >= 3)                  // nothing starts with it: offer spelling fixes
                for (auto& w : fuzzyWords(prefix)) {
                    if ((int)out.size() >= 4) break;
                    out.push_back({head + w, w, "word", vocabDf[lower_bound(vocab.begin(), vocab.end(), w) - vocab.begin()], true});
                }
        }
        for (auto& t : titles(ctx, prefix, 3)) out.push_back(t);
        if ((int)out.size() > limit) out.resize(limit);
        return out;
    }
};

static string jsonEscape(const string& s) {
    string o;
    for (unsigned char c : s) {
        if (c == '"') o += "\\\""; else if (c == '\\') o += "\\\\";
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o;
}

int main(int argc, char** argv) {
    string dir = argc > 1 ? argv[1] : (getenv("CINE_DATA") ? getenv("CINE_DATA") : "data");
    Autocompleter ac; ac.load(dir);
    cout << "READY" << endl;
    string line;
    while (getline(cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        string out = "{\"suggestions\":[";
        bool first = true;
        for (auto& s : ac.suggest(line)) {
            if (!first) out += ",";
            first = false;
            out += "{\"text\":\"" + jsonEscape(s.text) + "\",\"word\":\"" + jsonEscape(s.word) + "\",\"count\":" + to_string(s.count)
                 + ",\"kind\":\"" + s.kind + "\",\"fuzzy\":" + (s.fuzzy ? "true" : "false") + "}";
        }
        cout << out << "]}" << endl;
    }
}
