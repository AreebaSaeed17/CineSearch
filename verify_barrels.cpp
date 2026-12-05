// verify_barrels.cpp
// Test program: checks that reading a word through the barrels gives EXACTLY the same postings
// as the original inverted_index.txt, for every word, in random order (forces barrel switching).
// Build: g++ -O2 -std=c++17 verify_barrels.cpp -o verify_barrels
// Run:   ./verify_barrels [cacheSize]     (cacheSize = how many barrel directories may be in RAM, default 3)

#include "barrels.h"
#include <chrono>
#include <random>

int main(int argc, char** argv) {
    size_t cacheSize = argc > 1 ? atoi(argv[1]) : 3;

    // ground truth: read the whole inverted_index.txt into memory
    unordered_map<int, vector<Posting>> truth;
    {
        ifstream f("inverted_index.txt");
        string line;
        while (getline(f, line)) {
            istringstream ls(line);
            int wordId, docFreq;
            ls >> wordId >> docFreq;
            string token;
            while (ls >> token) {
                int d, fr, t;
                sscanf(token.c_str(), "%d:%d:%d", &d, &fr, &t);
                truth[wordId].push_back({d, fr, t});
            }
        }
    }

    BarrelManager barrels(cacheSize);
    if (!barrels.init()) { cout << "barrels_meta.txt not found. Run build_barrels first." << endl; return 1; }
    cout << "documents: " << barrels.totalDocs() << ", words: " << truth.size() << ", cache size: " << cacheSize << endl;

    // every word, in random order
    vector<int> ids;
    for (auto& entry : truth) ids.push_back(entry.first);
    mt19937 rng(42);
    shuffle(ids.begin(), ids.end(), rng);

    long long mismatches = 0;
    auto start = chrono::steady_clock::now();
    for (int wordId : ids) {
        vector<Posting> got = barrels.getPostings(wordId);
        const vector<Posting>& expected = truth[wordId];

        bool ok = got.size() == expected.size() && barrels.getDocFreq(wordId) == (int)expected.size();
        for (size_t i = 0; ok && i < got.size(); i++)
            ok = got[i].docId == expected[i].docId && got[i].frequency == expected[i].frequency
                 && got[i].inTitle == expected[i].inTitle;
        if (!ok) mismatches++;
    }
    double ms = chrono::duration<double, milli>(chrono::steady_clock::now() - start).count();

    cout << "checked " << ids.size() << " words, mismatches: " << mismatches << ", time: " << ms << " ms" << endl;
    cout << "word that does not exist -> " << barrels.getPostings(99999999).size() << " postings" << endl;
    return mismatches == 0 ? 0 : 1;
}