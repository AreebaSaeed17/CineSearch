// query_engine.h
// The search core: turns a query string into ranked document ids.
// It ties together the lexicon, the barrels (posting lists) and the semantic expander.
// The backend / UI should only talk to this class.
//
// How one query is answered
//   1. tokenize the query with the SAME tokenizer the indexer used
//   2. every query word becomes a GROUP = { the word itself } + { its similar words (semantic search) }
//      group[docId] = best score of that doc inside the group
//   3. AND across groups: a document must be in EVERY group  (so every query word is still required,
//      but "car" can be satisfied by a document that only says "vehicle")
//   4. score of a document = (sum of its group scores) * booster(docId)
//   5. sort, return the requested page

#pragma once
#include <cctype>
#include <cmath>
#include <functional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include "text_utils.h"
#include "barrels.h"
#include "semantic.h"

struct SearchResult {
    int   docId;
    float score;
};

struct SearchOutput {
    vector<SearchResult> results;                         // only the requested page
    size_t totalMatches = 0;                              // all matches (for "page 1 of N")
    vector<string> ignoredWords;                          // query words we could not use at all
    vector<pair<string, vector<string>>> expansions;      // query word -> similar words that were also searched
};

class QueryEngine {
public:
    // How good is ONE posting? Replace with setPostingScorer() if the ranking owner wants another formula.
    using PostingScorer = function<float(const Posting&, int docFreq, int totalDocs)>;
    // Extra multiplier per document (the place for metadata such as score / views / date). 1.0 = no effect.
    using DocBooster = function<float(int docId)>;

    float  synonymWeight    = 0.5f;   // a similar-word match counts at most half as much as an exact match
    double expandMaxDfRatio = 0.5;    // words in more than 50% of all docs ("the", "and", "of") are not expanded

    explicit QueryEngine(size_t cachedBarrels = 3) : barrels(cachedBarrels) {
        scorer  = defaultScorer;
        booster = [](int) { return 1.0f; };
    }

    // loads lexicon.txt, the barrels and (optionally) similar_words.txt
    bool init() {
        ifstream lexFile("lexicon.txt");
        if (!lexFile.is_open()) return false;
        string word; int id;
        while (lexFile >> word >> id) registerWord(word, id);

        if (!barrels.init()) return false;
        semanticLoaded = semantic.load();      // not an error if missing: semantic search is just OFF
        return true;
    }

    void setPostingScorer(PostingScorer s) { scorer = move(s); }
    void setDocBooster(DocBooster b)       { booster = move(b); }
    bool hasSemantic() const               { return semanticLoaded; }
    BarrelManager& barrelManager()         { return barrels; }   // for "add document": barrels.addDocument(...)

    // dynamic content: call this for every NEW word of a newly added document
    void registerWord(const string& word, int id) {
        unique_lock<shared_mutex> lock(lexMutex);
        lexicon[word] = id;
        if ((size_t)id >= wordOfId.size()) wordOfId.resize(id + 1);
        wordOfId[id] = word;
    }
        // dynamic content: id of a word, creating a NEW id if the dataset has never seen the word.
    // isNew tells the caller which of the two happened (new words must also be written to lexicon.txt)
    int getOrCreateWordId(const string& word, bool& isNew) {
        {
            shared_lock<shared_mutex> lock(lexMutex);
            auto it = lexicon.find(word);
            if (it != lexicon.end()) { isNew = false; return it->second; }
        }
        unique_lock<shared_mutex> lock(lexMutex);
        auto it = lexicon.find(word);                      // someone may have added it in the meantime
        if (it != lexicon.end()) { isNew = false; return it->second; }
        int id = (int)wordOfId.size();                     // ids are 0..N-1 without gaps, so next id = N
        lexicon[word] = id;
        wordOfId.push_back(word);
        isNew = true;
        return id;
    }
    // offset/limit = pagination (offset 0, limit 10 = first page of 10)
    SearchOutput search(const string& query, bool useSemantic = true, size_t offset = 0, size_t limit = 10) {
        SearchOutput out;
        useSemantic = useSemantic && semanticLoaded;
        const int totalDocs = barrels.totalDocs();

        // 1. tokens, without repeats ("car car" = "car")
        vector<string> tokens;
        unordered_set<string> seen;
        for (const string& t : tokenize(query))
            if (seen.insert(t).second) tokens.push_back(t);

        // 2. one group per query word
        vector<unordered_map<int, float>> groups;
        for (const string& tok : tokens) {
            unordered_map<int, float> group;
            vector<string> usedSimilar;
            bool tooCommon = false;

            int wordId = findWord(tok);                       // -1 if the dataset never contains this word
            if (wordId >= 0) {
                int df = barrels.getDocFreq(wordId);
                for (const Posting& p : barrels.getPostings(wordId))
                    group[p.docId] = scorer(p, df, totalDocs);
                tooCommon = df > expandMaxDfRatio * totalDocs;
            }

            // a word that is in no document can still be answered through its similar words ("automobile" -> "car")
            if (useSemantic && !tooCommon) {
                for (const SimilarWord& sw : semantic.getSimilar(tok)) {
                    int synDf = barrels.getDocFreq(sw.wordId);
                    if (synDf == 0 || synDf > expandMaxDfRatio * totalDocs) continue;

                    for (const Posting& p : barrels.getPostings(sw.wordId)) {
                        float s = scorer(p, synDf, totalDocs) * sw.similarity * synonymWeight;
                        auto it = group.find(p.docId);
                        if (it == group.end()) group[p.docId] = s;     // doc matched only through a similar word
                        else if (s > it->second) it->second = s;       // keep the BEST match, never add up
                    }
                    usedSimilar.push_back(wordText(sw.wordId));
                }
            }

            if (group.empty()) { out.ignoredWords.push_back(tok); continue; }
            if (!usedSimilar.empty()) out.expansions.push_back({tok, usedSimilar});
            groups.push_back(move(group));
        }
        if (groups.empty()) return out;

        // 3. intersection: walk the SMALLEST group and look each doc up in the others (O(1) per lookup),
        //    so the cost depends on the rarest query word, not on how many words the query has
        size_t smallest = 0;
        for (size_t i = 1; i < groups.size(); i++)
            if (groups[i].size() < groups[smallest].size()) smallest = i;

        vector<SearchResult> matches;
        for (const auto& entry : groups[smallest]) {
            float total = 0;
            bool inAll = true;
            for (const auto& g : groups) {
                auto it = g.find(entry.first);
                if (it == g.end()) { inAll = false; break; }
                total += it->second;
            }
            if (inAll) matches.push_back({entry.first, total * booster(entry.first)});
        }

        // 4. best first (ties: smaller docId first, so the order is always the same)
        out.totalMatches = matches.size();
        size_t upTo = min(matches.size(), offset + limit);
        auto better = [](const SearchResult& a, const SearchResult& b) {
            return a.score != b.score ? a.score > b.score : a.docId < b.docId;
        };
        partial_sort(matches.begin(), matches.begin() + upTo, matches.end(), better);

        for (size_t i = offset; i < upTo; i++) out.results.push_back(matches[i]);
        return out;
    }

private:
    BarrelManager    barrels;
    SemanticExpander semantic;
    bool             semanticLoaded = false;

    unordered_map<string, int> lexicon;     // word -> wordId
    vector<string>             wordOfId;    // wordId -> word (to show which similar words were used)
    shared_mutex               lexMutex;    // many searches may read, adding a word needs exclusive access

    PostingScorer scorer;
    DocBooster    booster;

    // BASELINE score of one posting:
    //   tf    : more occurrences = better, with diminishing returns (log)
    //   idf   : rare words matter more than common ones
    //   title : a word in the title/tags counts double
    static float defaultScorer(const Posting& p, int docFreq, int totalDocs) {
        float tf    = 1.0f + log((float)p.frequency);
        float idf   = log((totalDocs + 1.0f) / (docFreq + 1.0f));
        float title = p.inTitle ? 2.0f : 1.0f;
        return tf * idf * title;
    }

    int findWord(const string& word) {
        shared_lock<shared_mutex> lock(lexMutex);
        auto it = lexicon.find(word);
        return it == lexicon.end() ? -1 : it->second;
    }

    string wordText(int wordId) {
        shared_lock<shared_mutex> lock(lexMutex);
        return (size_t)wordId < wordOfId.size() ? wordOfId[wordId] : "?";
    }
};