// build_semantic.cpp  (OFFLINE step, run once after the indexes are built)
//
// Goal: for each word, find the TOP_K most similar words in OUR dataset and save them in similar_words.txt
//       one line per word:   word  neighbourWordId:similarity  neighbourWordId:similarity ...
//
// Two kinds of lines are written:
//   1. words that are in our lexicon      -> "car"   gets e.g. cars, vehicle, truck ...
//   2. common English words that are NOT in our lexicon (the first OOV_KEY_LIMIT lines of GloVe)
//      -> "automobile" can still be answered even if no document contains it.
// Neighbours are always words that DO exist in our lexicon, because only those can be found in documents.
//
// Why offline? At query time a synonym lookup is then one hash-map lookup, and the big GloVe file never has
// to be loaded into RAM (embeddings loaded at search time would count towards the 2GB limit).
//
// Similarity = cosine similarity = (a . b) / (|a| * |b|)
// We scale every vector to length 1 once, so |a| = |b| = 1 and cosine becomes just the dot product a . b
//
// Build:  g++ -O3 -march=native -fopenmp -std=c++17 build_semantic.cpp -o build_semantic
// Run:    ./build_semantic glove.6B.100d.txt

#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <queue>
#include <functional>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
using namespace std;

const int   TOP_K          = 5;       // synonyms kept per word
const float MIN_SIMILARITY = 0.70f;   // weaker matches are mostly "related" not "similar", drop them
const int   MIN_DOC_FREQ   = 5;       // a word must appear in >= 5 docs to be suggested as a synonym (skips typos)
const int   OOV_KEY_LIMIT  = 30000;   // GloVe is sorted by frequency: its first 30k words are "common English"

// our tokenizer only produces lowercase letters/digits, so only such words can ever be typed as a query word
bool isPlainWord(const string& w) {
    if (w.empty() || w.size() > 30) return false;
    for (unsigned char c : w) if (!isalnum(c) || isupper(c)) return false;
    return true;
}

bool isAllDigits(const string& w) {
    for (char c : w) if (!isdigit((unsigned char)c)) return false;
    return !w.empty();
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        cout << "Usage: ./build_semantic glove.6B.100d.txt" << endl;
        return 1;
    }
    auto startTime = chrono::steady_clock::now();

    // 1. load our lexicon: word -> wordId
    unordered_map<string, int> lexicon;
    {
        ifstream lexFile("lexicon.txt");
        if (!lexFile.is_open()) { cout << "lexicon.txt not found." << endl; return 1; }
        string word; int id;
        while (lexFile >> word >> id) lexicon[word] = id;
    }

    // 2. docFreq of every word = 2nd number of each line of inverted_index.txt
    vector<int> docFreqOf(lexicon.size(), 0);
    {
        ifstream invFile("inverted_index.txt");
        if (!invFile.is_open()) { cout << "inverted_index.txt not found." << endl; return 1; }
        string line;
        while (getline(invFile, line)) {
            int wordId, docFreq;
            if (sscanf(line.c_str(), "%d %d", &wordId, &docFreq) == 2 && wordId < (int)docFreqOf.size())
                docFreqOf[wordId] = docFreq;
        }
    }

    // 3. read GloVe. Keep a word only if it is
    //      TARGET  = in our lexicon and frequent enough  (can be suggested as a synonym), or
    //      KEY     = among the most common GloVe words    (gets its own line in similar_words.txt)
    ifstream gloveFile(argv[1]);
    if (!gloveFile.is_open()) { cout << "Could not open " << argv[1] << endl; return 1; }

    vector<string> words;      // row i -> the word
    vector<int>    wordIds;    // row i -> its wordId in OUR lexicon (-1 if the word is not in our lexicon)
    vector<char>   isTarget;   // row i -> can it be returned as a synonym?
    vector<float>  vectors;    // all vectors in ONE flat array: row i = [i*dim, (i+1)*dim)
    int dim = 0;
    long long lineNo = 0;

    string line;
    while (getline(gloveFile, line)) {
        lineNo++;
        size_t firstSpace = line.find(' ');
        if (firstSpace == string::npos) continue;

        // decide from the word alone BEFORE parsing the 100 numbers (most of GloVe's 400k words are skipped cheaply)
        string word = line.substr(0, firstSpace);
        if (!isPlainWord(word) || isAllDigits(word)) continue;

        auto it = lexicon.find(word);
        bool target = (it != lexicon.end() && docFreqOf[it->second] >= MIN_DOC_FREQ);
        bool key    = (lineNo <= OOV_KEY_LIMIT);
        if (!target && !key) continue;

        vector<float> row;
        const char* p = line.c_str() + firstSpace;
        char* end;
        while (true) {
            float v = strtof(p, &end);
            if (end == p) break;
            row.push_back(v);
            p = end;
        }
        if (dim == 0) dim = (int)row.size();
        if ((int)row.size() != dim) continue;

        // scale to length 1
        float norm = 0;
        for (float v : row) norm += v * v;
        norm = sqrt(norm);
        if (norm == 0) continue;
        for (float v : row) vectors.push_back(v / norm);

        words.push_back(word);
        wordIds.push_back(it != lexicon.end() ? it->second : -1);
        isTarget.push_back(target ? 1 : 0);
    }

    int n = (int)words.size();
    vector<int> targets;       // rows that may be returned as synonyms
    for (int i = 0; i < n; i++) if (isTarget[i]) targets.push_back(i);
    cout << "Words with vectors: " << n << " (dimension " << dim << "), usable as synonyms: " << targets.size() << endl;

    // 4. for every word, compare with every target and keep the TOP_K best.
    // best[i] = list of (similarity, row of neighbour), strongest first.
    // A min-heap of size TOP_K: the weakest of the current best sits on top, so a new candidate only has to
    // beat that one to get in. Total work O(n * targets * dim): fine as a one-time job.
    // The "omp" line runs the outer loop on all CPU cores (it is ignored if you compile without -fopenmp).
    vector<vector<pair<float, int>>> best(n);

    #pragma omp parallel for schedule(dynamic, 32)
    for (int i = 0; i < n; i++) {
        const float* a = &vectors[(size_t)i * dim];
        priority_queue<pair<float, int>, vector<pair<float, int>>, greater<pair<float, int>>> heap;

        for (int j : targets) {
            if (j == i) continue;
            const float* b = &vectors[(size_t)j * dim];
            float dot = 0;
            for (int d = 0; d < dim; d++) dot += a[d] * b[d];

            if (dot < MIN_SIMILARITY) continue;
            if ((int)heap.size() < TOP_K) heap.push({dot, j});
            else if (dot > heap.top().first) { heap.pop(); heap.push({dot, j}); }
        }

        // the heap pops weakest first, so reverse to get strongest first
        vector<pair<float, int>> sorted;
        while (!heap.empty()) { sorted.push_back(heap.top()); heap.pop(); }
        reverse(sorted.begin(), sorted.end());
        best[i] = move(sorted);
    }

    // 5. write the file
    ofstream out("similar_words.txt");
    int linesWritten = 0;
    for (int i = 0; i < n; i++) {
        if (best[i].empty()) continue;
        out << words[i];
        for (const auto& s : best[i]) out << " " << wordIds[s.second] << ":" << s.first;
        out << "\n";
        linesWritten++;
    }

    double secs = chrono::duration<double>(chrono::steady_clock::now() - startTime).count();
    cout << "Done. Wrote similar_words.txt with " << linesWritten << " words in " << secs << " s" << endl;
    return 0;
}