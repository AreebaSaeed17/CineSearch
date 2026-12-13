#pragma once
#include <vector>
#include <string>
#include <algorithm>
#include <unordered_map>
#include "../indexing-phase1/text_utils.h"
#include "index_loader.h"
#include "ranking.h"
using namespace std;

struct SearchResult {
    int docId;
    double score;
    int matchedWords;   // how many query concepts (exact or synonym) this doc matched
};

inline vector<SearchResult> searchQuery(
    IndexLoader& index,
    const string& query,
    vector<string>& unknownWords,
    vector<pair<string, vector<string>>>* expansions = nullptr, // optional: shows expanded words
    bool useSemantic = true
) {
    vector<string> words = tokenize(query);
    sort(words.begin(), words.end());
    words.erase(unique(words.begin(), words.end()), words.end());

    int totalDocs = index.totalDocs();
    vector<double> textScore(totalDocs, 0.0);
    vector<int> matchedCount(totalDocs, 0);
    vector<int> candidateDocs;

    // Skip semantic expansion for ultra-common words (>50% of all docs, like "the" or "movie")
    const double MAX_EXPAND_DF_RATIO = 0.5;

    for (const string& word : words) {
        // Maps docId -> best score for THIS query word (across exact match + its synonyms)
        unordered_map<int, double> groupBestScore;
        bool tooCommon = false;

        int wordId = index.getWordId(word);
        if (wordId != -1) {
            vector<Posting> postings = index.getPostings(wordId);
            int df = (int)postings.size();
            if (df > 0) {
                double rarity = calculateRarity(totalDocs, df);
                for (const Posting& posting : postings) {
                    groupBestScore[posting.docId] = calculateWordScore(posting, rarity);
                }
            }
            if (df > MAX_EXPAND_DF_RATIO * totalDocs) {
                tooCommon = true;
            }
        }

        // Semantic expansion (also rescues OOV words where wordId == -1)
        if (useSemantic && index.hasSemantic && !tooCommon) {
            const vector<SimilarWord>& similars = index.semantic.getSimilar(word);
            vector<string> usedSynonyms;

            for (const SimilarWord& sw : similars) {
                vector<Posting> synPostings = index.getPostings(sw.wordId);
                int synDf = (int)synPostings.size();
                if (synDf == 0 || synDf > MAX_EXPAND_DF_RATIO * totalDocs) continue;

                double synRarity = calculateRarity(totalDocs, synDf);
                for (const Posting& posting : synPostings) {
                    double s = calculateWordScore(posting, synRarity) * sw.similarity * SYNONYM_WEIGHT;
                    auto it = groupBestScore.find(posting.docId);
                    if (it == groupBestScore.end()) {
                        groupBestScore[posting.docId] = s;
                    } else if (s > it->second) {
                        it->second = s; // keep best match within this word's group
                    }
                }

                if (sw.wordId >= 0 && sw.wordId < (int)index.idToWord.size()) {
                    usedSynonyms.push_back(index.idToWord[sw.wordId]);
                }
            }

            if (expansions != nullptr && !usedSynonyms.empty()) {
                expansions->push_back({word, usedSynonyms});
            }
        }

        // Only mark word as unknown if NEITHER exact match NOR any synonym matched
        if (groupBestScore.empty()) {
            unknownWords.push_back(word);
            continue;
        }

        // Merge this query word's group into global candidate scores
        for (const auto& entry : groupBestScore) {
            int docId = entry.first;
            if (matchedCount[docId] == 0) {
                candidateDocs.push_back(docId);
            }
            matchedCount[docId]++;
            textScore[docId] += entry.second;
        }
    }

    vector<SearchResult> results;
    results.reserve(candidateDocs.size());
    for (int docId : candidateDocs) {
        SearchResult result;
        result.docId = docId;
        result.matchedWords = matchedCount[docId];
        result.score = textScore[docId] + calculateMetadataScore(index.docs[docId]);
        results.push_back(result);
    }

    sort(results.begin(), results.end(), [](const SearchResult& a, const SearchResult& b) {
        if (a.matchedWords != b.matchedWords) return a.matchedWords > b.matchedWords;
        return a.score > b.score;
    });

    return results;
}