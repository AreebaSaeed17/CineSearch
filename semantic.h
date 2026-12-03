// semantic.h
// Loads similar_words.txt (made by build_semantic) and answers: "which dataset words are similar to this word?"
// The key is the WORD ITSELF (not its id), so it also works for query words that are not in our lexicon.
// Size is a few MB at most, and the GloVe file is never loaded at search time.

#pragma once
#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
using namespace std;

struct SimilarWord {
    int   wordId;       // id of the similar word in OUR lexicon
    float similarity;   // cosine similarity, between 0.7 and 1.0 here
};

class SemanticExpander {
public:
    // line format:  word  id:similarity  id:similarity ...
    bool load(const string& filename = "similar_words.txt") {
        ifstream in(filename);
        if (!in.is_open()) return false;

        string line;
        while (getline(in, line)) {
            size_t space = line.find(' ');
            if (space == string::npos) continue;

            vector<SimilarWord> list;
            const char* p = line.c_str() + space;
            char* end;
            while (true) {
                long id = strtol(p, &end, 10);        // skips the leading space itself
                if (end == p) break;
                p = end + 1;                           // skip ':'
                float sim = strtof(p, &end);
                p = end;
                list.push_back({(int)id, sim});
            }
            neighbours[line.substr(0, space)] = move(list);
        }
        return true;
    }

    // empty list if we know nothing about this word
    const vector<SimilarWord>& getSimilar(const string& word) const {
        static const vector<SimilarWord> none;
        auto it = neighbours.find(word);
        return it == neighbours.end() ? none : it->second;
    }

    size_t size() const { return neighbours.size(); }

private:
    unordered_map<string, vector<SimilarWord>> neighbours;
};