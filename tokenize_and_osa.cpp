// CineSearch autocomplete (C++)
//
// Build:  g++ -O2 -std=c++17 autocomplete.cpp -o autocomplete
// Run:    ./autocomplete ./data          (needs lexicon.txt, forward_index.txt, docs.txt)
//
// Protocol (line based, so Flask can talk to it over a pipe):
//   - prints "READY" on stdout once the index is loaded (stats go to stderr)
//   - for every line read on stdin (the text typed so far) it prints ONE line of JSON:
//       {"suggestions":[{"text":"...","word":"...","count":12,"kind":"word","fuzzy":false}, ...]}
//
// Suggestion kinds (same behaviour as the Python version):
//   word   - completion of the last word, ranked by co-occurrence with the words already typed
//   title  - popular question titles containing the typed words
//   word + fuzzy:true - "did you mean" spelling fix when nothing starts with the typed prefix

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>
using namespace std;

static const double STOP_RATIO = 0.4;     // words in >40% of docs are ignored as context
static const size_t FUZZY_POOL = 6000;    // most common words per first letter used for spell fixes

struct Doc { bool question = false; int score = 0; long long views = 0; string title; };
struct Sugg { string text, word, kind; long long count; bool fuzzy; };

static bool isAlnum(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
static string lower(string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; }

static vector<string> tokenize(const string& text) {          // mirrors tokenize() in app.py
    vector<string> out; string cur;
    for (char c : text) {
        if (isAlnum(c)) cur += (c >= 'A' && c <= 'Z') ? char(c + 32) : c;
        else if (!cur.empty()) { if (cur.size() <= 30) out.push_back(cur); cur.clear(); }
    }
    if (!cur.empty() && cur.size() <= 30) out.push_back(cur);
    return out;
}

// Edit distance with adjacent swaps; gives up (returns limit+1) once it exceeds `limit`.
static int osa(const string& a, const string& b, int limit) {
    int la = a.size(), lb = b.size();
    if (abs(la - lb) > limit) return limit + 1;
    vector<int> prev2(lb + 1), prev(lb + 1), cur(lb + 1);
    for (int j = 0; j <= lb; j++) prev[j] = j;
    for (int i = 1; i <= la; i++) {
        cur[0] = i; int rowMin = cur[0];
        for (int j = 1; j <= lb; j++) {
            int v = min({ prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] != b[j - 1]) });
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) v = min(v, prev2[j - 2] + 1);
            cur[j] = v; rowMin = min(rowMin, v);
        }
        if (rowMin > limit) return limit + 1;
        prev2 = prev; prev = cur;
    }
    return prev[lb];
}