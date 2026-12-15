// content_adder.h
// Dynamic content addition: put NEW documents into the running search engine.
//
// Three ways in (all end in the same addOne() function):
//   1. JSON      addFromJsonString / addFromJsonFile   (dataset field names: Title, Body, Tags, Score, ...)
//   2. text file addFromTextString / addFromTextFile   (line 1 = title, optional "Tags: a, b" line, rest = body)
//   3. manual    addManual(NewDocument)                (the UI form)
//
// What addOne() does for one document (same steps as the offline pipeline, so ranking treats it like any other):
//   a. clean + tokenize with the SAME functions the indexer used
//   b. give new words a new wordId (and write them to lexicon.txt)
//   c. append a line to forward_index.txt and docs.txt      -> survives a rebuild of the barrels
//   d. barrels.addDocument(...)  puts the postings into the DELTA index -> searchable immediately
// Searches are never blocked for long: all the slow work (cleaning, tokenizing) happens before the short
// exclusive lock inside the barrels. Several adders at once are queued one after the other (writeMutex).

#pragma once
#include <chrono>
#include <ctime>
#include <functional>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include "../barrels/barrels.h"
#include "../indexing-phase1/text_utils.h"


// ---------------------------------------------------------------- the document that is added
struct NewDocument {
    string title;
    string body;
    string tags;                  // "car,engine"  or dataset style "<car><engine>"
    string postType = "1";        // "1" = question, "2" = answer (same as the dataset)
    string postId;                // empty -> generated
    string parentId = "0";
    string date;                  // empty -> now
    string score = "0";           // ranking metadata, same fields as the dataset
    string views = "0";
    bool   bodyIsHtml = false;    // true for JSON in dataset format: the body still has <p> tags and &lt; entities
};

struct AddResult {
    bool   ok = false;
    int    docId = -1;
    int    newWords = 0;          // words the dataset had never seen
    double ms = 0;
    string error;
};

struct BatchResult {
    int    added = 0, skipped = 0;
    vector<int>    docIds;
    vector<string> errors;
    double ms = 0;
};

// ---------------------------------------------------------------- tiny JSON reader (no external library)
struct JsonValue {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    string text;                                   // String: the text.  Number/Bool: as written
    vector<JsonValue> items;                       // Array
    vector<pair<string, JsonValue>> fields;        // Object

    const JsonValue* get(const string& key) const {
        for (const auto& f : fields) if (f.first == key) return &f.second;
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(const string& source) : src(source) {}

    bool parse(JsonValue& out, string& error) {
        try {
            if (src.compare(0, 3, "\xEF\xBB\xBF") == 0) pos = 3;        // skip UTF-8 byte order mark
            skipSpace();
            out = parseValue(0);
            skipSpace();
            if (pos != src.size()) fail("unexpected text after the JSON value");
            return true;
        } catch (const runtime_error& e) {
            error = e.what();
            return false;
        }
    }

private:
    const string& src;
    size_t pos = 0;

    [[noreturn]] void fail(const string& what) { throw runtime_error(what + " (at character " + to_string(pos) + ")"); }
    void skipSpace() { while (pos < src.size() && isspace((unsigned char)src[pos])) pos++; }
    char peek() { if (pos >= src.size()) fail("unexpected end of JSON"); return src[pos]; }

    JsonValue parseValue(int depth) {
        if (depth > 64) fail("JSON nested too deeply");
        char c = peek();
        JsonValue v;
        if (c == '{') {
            v.type = JsonValue::Object;
            pos++; skipSpace();
            if (peek() == '}') { pos++; return v; }
            while (true) {
                skipSpace();
                if (peek() != '"') fail("expected a quoted field name");
                string key = parseString();
                skipSpace();
                if (peek() != ':') fail("expected ':'");
                pos++; skipSpace();
                v.fields.push_back({key, parseValue(depth + 1)});
                skipSpace();
                char d = peek(); pos++;
                if (d == '}') break;
                if (d != ',') fail("expected ',' or '}'");
            }
        } else if (c == '[') {
            v.type = JsonValue::Array;
            pos++; skipSpace();
            if (peek() == ']') { pos++; return v; }
            while (true) {
                skipSpace();
                v.items.push_back(parseValue(depth + 1));
                skipSpace();
                char d = peek(); pos++;
                if (d == ']') break;
                if (d != ',') fail("expected ',' or ']'");
            }
        } else if (c == '"') {
            v.type = JsonValue::String;
            v.text = parseString();
        } else if (src.compare(pos, 4, "true") == 0)  { v.type = JsonValue::Bool; v.text = "true";  pos += 4; }
        else if   (src.compare(pos, 5, "false") == 0) { v.type = JsonValue::Bool; v.text = "false"; pos += 5; }
        else if   (src.compare(pos, 4, "null") == 0)  { v.type = JsonValue::Null; pos += 4; }
        else {
            size_t start = pos;
            while (pos < src.size() && string("+-0123456789.eE").find(src[pos]) != string::npos) pos++;
            if (pos == start) fail("unexpected character");
            v.type = JsonValue::Number;
            v.text = src.substr(start, pos - start);
        }
        return v;
    }

    static void appendUtf8(string& s, unsigned cp) {
        if (cp < 0x80) s += (char)cp;
        else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
        else { s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 0x3F)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
    }

    unsigned parseHex4() {
        if (pos + 4 > src.size()) fail("bad \\u escape");
        unsigned v = 0;
        for (int i = 0; i < 4; i++) {
            char h = src[pos++];
            v <<= 4;
            if (h >= '0' && h <= '9') v |= h - '0';
            else if (h >= 'a' && h <= 'f') v |= h - 'a' + 10;
            else if (h >= 'A' && h <= 'F') v |= h - 'A' + 10;
            else fail("bad \\u escape");
        }
        return v;
    }

    string parseString() {
        pos++;                                          // opening quote
        string out;
        while (true) {
            if (pos >= src.size()) fail("string is not closed");
            char c = src[pos++];
            if (c == '"') break;
            if (c != '\\') { out += c; continue; }
            if (pos >= src.size()) fail("string is not closed");
            char e = src[pos++];
            switch (e) {
                case '"': out += '"'; break;   case '\\': out += '\\'; break;  case '/': out += '/'; break;
                case 'b': out += '\b'; break;  case 'f': out += '\f'; break;   case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;  case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp = parseHex4();
                    if (cp >= 0xD800 && cp < 0xDC00 && src.compare(pos, 2, "\\u") == 0) {   // surrogate pair
                        pos += 2;
                        unsigned low = parseHex4();
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: fail("bad escape in string");
            }
        }
        return out;
    }
};

// ---------------------------------------------------------------- the adder
class ContentAdder {
public:
    // called after every successfully added document (e.g. so the ranking code can remember its score/views/date)
    using Listener = function<void(int docId, const NewDocument&)>;

    using DocCountFn = function<int()>;
    explicit ContentAdder(BarrelManager& b, unordered_map<string, int>& lex, vector<string>& idMap, DocCountFn countFn)
    : barrels(b), lexicon(lex), idToWord(idMap), nextDocIdFn(move(countFn)) {}
    void setListener(Listener l) { listener = move(l); }

    // 3. manual (UI form)
    AddResult addManual(const NewDocument& doc) { return addOne(doc); }

    // 1. JSON: an array of objects, one object, or JSON Lines (one object per line)
    BatchResult addFromJsonString(const string& json) {
        BatchResult batch;
        auto t0 = chrono::steady_clock::now();

        vector<JsonValue> objects;
        JsonValue root; string error;
        if (JsonParser(json).parse(root, error)) {
            if (root.type == JsonValue::Array)       objects = root.items;
            else if (root.type == JsonValue::Object) objects.push_back(root);
            else batch.errors.push_back("JSON must be an object or an array of objects");
        } else {
            // maybe JSON Lines: every line is its own object
            istringstream lines(json);
            string line; int lineNo = 0; bool allOk = true;
            vector<JsonValue> perLine;
            while (getline(lines, line)) {
                lineNo++;
                if (line.find_first_not_of(" \t\r\n") == string::npos) continue;
                JsonValue v; string lineError;
                if (!JsonParser(line).parse(v, lineError) || v.type != JsonValue::Object) { allOk = false; break; }
                perLine.push_back(v);
            }
            if (allOk && !perLine.empty()) objects = perLine;
            else batch.errors.push_back("invalid JSON: " + error);
        }

        int index = 0;
        for (const JsonValue& obj : objects) {
            index++;
            if (obj.type != JsonValue::Object) { batch.skipped++; batch.errors.push_back("item " + to_string(index) + ": not an object"); continue; }
            AddResult r = addOne(documentFromJson(obj));
            if (r.ok) { batch.added++; batch.docIds.push_back(r.docId); }
            else      { batch.skipped++; batch.errors.push_back("item " + to_string(index) + ": " + r.error); }
        }
        batch.ms = chrono::duration<double, milli>(chrono::steady_clock::now() - t0).count();
        return batch;
    }

    BatchResult addFromJsonFile(const string& path) {
        string content;
        if (!readWholeFile(path, content)) { BatchResult b; b.errors.push_back("cannot open " + path); return b; }
        return addFromJsonString(content);
    }

    // 2. plain text: line 1 = title, optional line 2 "Tags: a, b", everything else = body
    AddResult addFromTextString(const string& text) {
        vector<string> lines;
        istringstream in(text);
        string line;
        while (getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
        size_t i = 0;
        while (i < lines.size() && lines[i].find_first_not_of(" \t") == string::npos) i++;     // skip blank lines
        if (i >= lines.size()) { AddResult r; r.error = "the text file is empty"; return r; }

        NewDocument doc;
        doc.title = lines[i++];
        if (i < lines.size() && lines[i].size() >= 5 && lowercase(lines[i].substr(0, 5)) == "tags:") {
            doc.tags = trimSpaces(lines[i].substr(5));
            i++;
        }
        for (; i < lines.size(); i++) doc.body += lines[i] + "\n";
        if (doc.body.find_first_not_of(" \t\n") == string::npos) doc.body = doc.title;      // one-line file
        return addOne(doc);
    }

    AddResult addFromTextFile(const string& path) {
        string content;
        if (!readWholeFile(path, content)) { AddResult r; r.error = "cannot open " + path; return r; }
        return addFromTextString(content);
    }

private:
    BarrelManager& barrels; 
    unordered_map<string, int>& lexicon; 
    vector<string>& idToWord; 
    DocCountFn nextDocIdFn;
    Listener     listener;
    mutex        writeMutex;        // one document is written at a time

    struct WordInfo { int frequency = 0; int inTitle = 0; };

    static string trimSpaces(const string& s) {
        size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == string::npos ? "" : s.substr(a, b - a + 1);
    }

    static string lowercase(string s) { for (char& c : s) c = (char)tolower((unsigned char)c); return s; }

    static bool readWholeFile(const string& path, string& out) {
        ifstream f(path, ios::binary);
        if (!f.is_open()) return false;
        stringstream buffer;
        buffer << f.rdbuf();
        out = buffer.str();
        return true;
    }

    // same cleaning the dataset parser used for the Tags attribute:  "<sci-fi><time-travel>" -> "sci-fi,time-travel"
    static string tagsToCommaList(const string& rawTags) {
        string t = decodeXmlEntities(rawTags);
        t = replaceAll(t, "><", ",");
        t = replaceAll(t, "<", "");
        t = replaceAll(t, ">", "");
        string out;
        stringstream ss(t);
        string tag;
        while (getline(ss, tag, ',')) {
            tag = trimSpaces(tag);
            if (tag.empty()) continue;
            for (char& c : tag) c = (c == ' ') ? '-' : (char)tolower((unsigned char)c);
            out += (out.empty() ? "" : ",") + tag;
        }
        return out;
    }


    static string nowIso() {
        time_t now = time(nullptr);
        tm utc = *gmtime(&now);
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S.000", &utc);
        return buf;
    }

    // score / views must be numbers, otherwise the ranking could break on them
    static string numberOr(const string& s, const string& fallback) {
        size_t start = (!s.empty() && s[0] == '-') ? 1 : 0;
        if (s.size() <= start) return fallback;
        for (size_t i = start; i < s.size(); i++) if (!isdigit((unsigned char)s[i])) return fallback;
        return s;
    }

    // text of a JSON field (several accepted spellings). arrays are joined with commas (tags: ["a","b"])
    static string fieldText(const JsonValue& obj, initializer_list<const char*> names) {
        for (const char* name : names) {
            const JsonValue* v = obj.get(name);
            if (!v) continue;
            if (v->type == JsonValue::String || v->type == JsonValue::Number || v->type == JsonValue::Bool) return v->text;
            if (v->type == JsonValue::Array) {
                string joined;
                for (const JsonValue& item : v->items) {
                    if (!joined.empty()) joined += ",";
                    joined += item.text;
                }
                return joined;
            }
        }
        return "";
    }

    static NewDocument documentFromJson(const JsonValue& obj) {
        NewDocument d;
        d.title      = fieldText(obj, {"Title", "title"});
        d.body       = fieldText(obj, {"Body", "body", "Text", "text"});
        d.tags       = fieldText(obj, {"Tags", "tags"});
        d.postId     = fieldText(obj, {"Id", "id"});
        d.date       = fieldText(obj, {"CreationDate", "creationDate", "date"});
        string type  = fieldText(obj, {"PostTypeId", "postTypeId"});
        if (!type.empty()) d.postType = type;
        string parent = fieldText(obj, {"ParentId", "parentId"});
        if (!parent.empty()) d.parentId = parent;
        d.score      = fieldText(obj, {"Score", "score"});
        d.views      = fieldText(obj, {"ViewCount", "viewCount", "views"});
        d.bodyIsHtml = true;                              // dataset bodies are HTML
        return d;
    }

    // ---- the core: index ONE document ----
    AddResult addOne(const NewDocument& input) {
        AddResult result;
        auto t0 = chrono::steady_clock::now();

        // a. clean (no lock needed, this is the slow part)
        string title    = input.bodyIsHtml ? decodeXmlEntities(input.title) : input.title;
        string tags     = tagsToCommaList(input.tags);
        string bodyText = input.bodyIsHtml ? removeHtmlTags(decodeXmlEntities(input.body)) : input.body;

        vector<string> titleTokens = tokenize(title + " " + tags);     // same as the offline indexer
        vector<string> bodyTokens  = tokenize(bodyText);
        if (titleTokens.empty() && bodyTokens.empty()) {
            result.error = "the document has no searchable words";
            return result;
        }

        string score = numberOr(input.score, "0");
        string views = numberOr(input.views, "0");
        string date  = input.date.empty() ? nowIso() : input.date;
        string parentId = input.parentId.empty() ? "0" : input.parentId;
        string postType = (input.postType == "2") ? "2" : "1";

        // b..d. one writer at a time
        lock_guard<mutex> lock(writeMutex);

        ofstream lexOut("lexicon.txt", ios::app);
        ofstream fwdOut("forward_index.txt", ios::app);
        ofstream docsOut("docs.txt", ios::app);
        if (!lexOut || !fwdOut || !docsOut) {
            result.error = "cannot write lexicon.txt / forward_index.txt / docs.txt (run from the index folder?)";
            return result;
        }


        int docId = nextDocIdFn();                                     // next free id (adders are serialized)
        string postId = input.postId.empty() ? to_string(2000000000 + docId) : input.postId;

        unordered_map<int, WordInfo> wordsInDoc;
        auto idOf = [&](const string& w) {
            auto it = lexicon.find(w);
            if (it != lexicon.end()) return it->second;
            int id = (int)idToWord.size();
            lexicon[w] = id;
            idToWord.push_back(w);
            lexOut << w << " " << id << "\n";
            result.newWords++;
            return id;
        };
        for (const string& w : titleTokens) { WordInfo& wi = wordsInDoc[idOf(w)]; wi.frequency++; wi.inTitle = 1; }
        for (const string& w : bodyTokens)  { wordsInDoc[idOf(w)].frequency++; }

        // forward index line:  docId wordId:frequency:inTitle ...
        vector<DocWord> postings;
        fwdOut << docId;
        for (const auto& entry : wordsInDoc) {
            fwdOut << " " << entry.first << ":" << entry.second.frequency << ":" << entry.second.inTitle;
            postings.push_back({entry.first, entry.second.frequency, entry.second.inTitle});
        }
        fwdOut << "\n";

        // docs.txt line (metadata for ranking / display), same columns as the offline version
        docsOut << docId << "\t" << postId << "\t" << postType << "\t" << score << "\t" << views << "\t" << date << "\t"
                << makeOneLine(tags) << "\t" << makeOneLine(title) << "\t" << makeOneLine(bodyText.substr(0, 200)) << "\t"
                << parentId << "\n";

        lexOut.flush(); fwdOut.flush(); docsOut.flush();

        // d. make it searchable (delta index: short exclusive lock inside, searches keep running)
        barrels.addDocument(docId, postings);

        result.ok = true;
        result.docId = docId;
        result.ms = chrono::duration<double, milli>(chrono::steady_clock::now() - t0).count();

        if (listener) {
            NewDocument shown = input;
            shown.title = title; shown.body = bodyText; shown.tags = tags;
            shown.score = score; shown.views = views; shown.date = date; shown.postId = postId;
            listener(docId, shown);
        }
        return result;
    }
};