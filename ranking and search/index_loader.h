/* Loads the files made by the indexer so the search code can use them.
The inverted index is NOT loaded fully into memory.
If barrels exist, the postings are read from the barrels (see barrels.h).
If not, we remember where each word's line starts in inverted_index.txt
and read that single line when a query needs the word.
*/
#pragma once
#include <iostream>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <unordered_map>
using namespace std;

#include "../barrels/barrels.h"              // also defines struct Posting (docId, frequency, inTitle)
#include "../semantic/semantic.h"            // loads similar_words.txt for semantic search

// Stores metadata about one document
    // one document = (one line of docs.txt)
struct DocInfo {
    string postId;
    int postType = 1;    // 1 = question, 2 = answer
    int score = 0;       // upvotes
    int views = 0;
    int parentId = 0;
    string date;
    string tags;
    string title;
    string snippet;
};

const string SITE_URL = "https://movies.stackexchange.com";

// Builds the link to the original post on Stack Exchange.
inline string getPostUrl(const DocInfo& doc) {
    if (doc.postType == 1) return SITE_URL + "/questions/" + doc.postId;
    return SITE_URL + "/a/" + doc.postId;   // answers redirect to their question
}

class IndexLoader {
public:
    // map of lexicons
        // lexicon stores each word and its wordid as key-value pair
    unordered_map<string, int> lexicon;
    // reverse lexicon: stores wordId -> word string (used to display expanded synonyms)
    vector<string> idToWord;
    // semantic expander (loads similar_words.txt if available)
    SemanticExpander semantic;
    bool hasSemantic = false;

    // list of docs
        // each entry in the list is info of one document
    vector<DocInfo> docs;
    unordered_map<int, int> postIdToDocId;       // Stack Exchange post id -> docId
    unordered_map<int, vector<int>> answersOf;   // question docId -> its answer docIds

    // Loads everything from the given folder
    // Returns false if lexicon.txt or docs.txt is missing
    // If barrels_meta.txt is found in the folder, barrels are used.
    // Otherwise it falls back to reading inverted_index.txt directly.
    bool loadAll(const string& dataFolder) {
        if (!loadLexicon(dataFolder + "/lexicon.txt")) return false;
        if (!loadDocs(dataFolder + "/docs.txt")) return false;

        // Optional: if similar_words.txt exists in dataFolder, enable semantic search
        hasSemantic = semantic.load(dataFolder + "/similar_words.txt");
        if (hasSemantic) {
            cout << "Loaded semantic expansions (" << semantic.size() << " words)" << endl;
        }

        barrelFolder() = dataFolder;      // tell the barrel code where its files are
        if (barrels.init()) {
            useBarrels = true;
            cout << "Using barrels" << endl;
            return true;
        }
        cout << "Barrels not found, reading inverted_index.txt directly" << endl;
        return loadInvertedIndexPositions(dataFolder + "/inverted_index.txt");
    }

    // takes the word being searched as an input
    // Returns the id of a word or -1 if the word is not in the lexicon
    int getWordId(const string& word) const {
        auto it = lexicon.find(word);
        if (it == lexicon.end()) return -1;
        return it->second;
    }

    int totalDocs() const { return (int)docs.size(); }

    const vector<int>& getAnswers(int questionDocId) const {
        static const vector<int> none;
        auto it = answersOf.find(questionDocId);
        return it == answersOf.end() ? none : it->second;
    }

    // Returns the list of documents for one word
    // with barrels: the barrel code finds the right barrel and reads only that word's line
    // without barrels: uses the directory made by loadInvertedIndexPositions()
    //                  to jump straight to the line containing that word.
    vector<Posting> getPostings(int wordId) {
        if (useBarrels) return barrels.getPostings(wordId);

        vector<Posting> postings;

        auto it = lineStart.find(wordId);
        if (it == lineStart.end()) return postings;

        invertedFile.clear();
        invertedFile.seekg(it->second);   // jump to this word's line

        string line;
        getline(invertedFile, line);

        istringstream lineStream(line);
        int wordIdInFile, documentCount;
        lineStream >> wordIdInFile >> documentCount;

        postings.reserve(documentCount);
        string token;
        while (lineStream >> token) {
            Posting posting;
            sscanf(token.c_str(), "%d:%d:%d", &posting.docId, &posting.frequency, &posting.inTitle);
            postings.push_back(posting);
        }
        return postings;
    }

private:
    BarrelManager barrels;       // reads postings from the barrel files
    bool useBarrels = false;     // true if barrels_meta.txt was found

    // read the actual invertedindex.txt (only used when there are no barrels)
    ifstream invertedFile;
    unordered_map<int, streampos> lineStart;

    bool loadLexicon(const string& path) {
        ifstream file(path);
        if (!file.is_open()) { cout << "Cannot open " << path << endl; return false; }

        string word;
        int wordId;
        while (file >> word >> wordId) {
            lexicon[word] = wordId;
            if (wordId >= (int)idToWord.size()) {
                idToWord.resize(wordId + 1);
            }
            idToWord[wordId] = word;
        }
        return true;
    }

    void buildAnswerLinks() {
        for (int i = 0; i < (int)docs.size(); i++) {
            if (docs[i].postType != 2) continue;
            auto it = postIdToDocId.find(docs[i].parentId);
            if (it != postIdToDocId.end()) answersOf[it->second].push_back(i);
        }
        // best-voted answer first
        for (auto& entry : answersOf)
            sort(entry.second.begin(), entry.second.end(),
                 [&](int a, int b) { return docs[a].score > docs[b].score; });
    }

    bool loadDocs(const string& path) {
        ifstream file(path);
        if (!file.is_open()) { cout << "Cannot open " << path << endl; return false; }

        string line;
        while (getline(file, line)) {
            istringstream lineStream(line);
            string docIdText, postType, score, views;
            DocInfo doc;

            // fields are separated by tabs
            // read until a tab appears
            // the tab means that the particular field has ended
            getline(lineStream, docIdText, '\t');
            getline(lineStream, doc.postId, '\t');
            getline(lineStream, postType, '\t');
            getline(lineStream, score, '\t');
            getline(lineStream, views, '\t');
            getline(lineStream, doc.date, '\t');
            getline(lineStream, doc.tags, '\t');
            getline(lineStream, doc.title, '\t');
            getline(lineStream, doc.snippet, '\t');
            string parentIdText;
            getline(lineStream, parentIdText);
            doc.parentId = atoi(parentIdText.c_str());

            // atoi = convert strings into integers
            doc.postType = atoi(postType.c_str());
            doc.score = atoi(score.c_str());
            doc.views = atoi(views.c_str());
            postIdToDocId[atoi(doc.postId.c_str())] = (int)docs.size();
            docs.push_back(doc);   // line number = docId
        }
        buildAnswerLinks();
        return true;
    }

    // Goes through the inverted index file once and remembers where each line starts.
    // Instead of loading the entire inverted index into RAM, it builds a directory.
    // When loadInvertedIndexPositions() runs, it visits every line and stores:
    //          wordId -> start position for each of the words
    // now later when we pass in a word to search in the later defined function, we seek help from here to jump straight
    // to the line that has that wordid instead of reading every line of the file.
    bool loadInvertedIndexPositions(const string& path) {
        invertedFile.open(path);
        if (!invertedFile.is_open()) { cout << "Cannot open " << path << endl; return false; }

        string line;
        while (true) {
            streampos position = invertedFile.tellg();
            if (!getline(invertedFile, line)) break;

            int wordId;
            if (sscanf(line.c_str(), "%d", &wordId) == 1) {
                lineStart[wordId] = position;
            }
        }
        invertedFile.clear();
        return true;
    }
};