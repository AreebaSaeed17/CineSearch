# CineSearch

## G++ Compile Codes
- g++ -O2 -std=c++17 indexing-phase1/build_forward_index.cpp -o build_forward
- g++ -O2 -std=c++17 indexing-phase1/build_inverted_index.cpp -o build_inverted 
- g++ -O2 -std=c++17 barrels/build_barrels.cpp -o build_barrels 
- g++ -O3 -std=c++17 -fopenmp semantic/build_semantic.cpp -o build_semantic 
- g++ -O2 -std=c++17 "New UI/search_bridge.cpp" -o "New UI/search_bridge" 
- g++ -O2 -std=c++17 autocomplete/autocomplete.cpp -o "New UI/autocomplete" 

## Build Indexes
```bash
mkdir output
cd output
../build_forward /path/to/Posts.xml
../build_inverted
../build_barrels
../build_semantic /path/to/glove.6B.100d.txt
cd ..
```

## Run The Website
- pip install -r "New UI/requirements.txt" 
- cd "New UI" 
- python app.py 

## Code Pipeline
![Graphical Representation](images/pipeline%20graph.png)
CineSearch is a database-free search engine for Movies & TV Stack Exchange that returns matching questions, answers, and links to original posts using plain text files. Its architecture splits work into a one-time sequential offline pipeline (build_forward_index, build_inverted_index, build_barrels, and build_semantic) that builds index and semantic files, and an online stage where a Python (Flask) web server handles browser requests over HTTP and communicates via pipes with two C++ processes (search_bridge and autocomplete) that load disk data at startup for fast responses.

## Search Bridge Function Within The System
The search bridge is a small C++ program that sits between the web page and your search backend. Flask can't call your C++ code directly, so it starts search_bridge once and keeps it running. When someone searches, Flask sends it one line of text containing the query, page number, result type and whether to use similar words. The bridge loads your lexicon and documents, reads the postings for each query word from the barrel files, scores them using the formulas in ranking.h, and adds the similar words from similar_words.txt when that option is on. It then sorts the results and sends back one line of JSON, which Flask passes to the page. It also handles the "Add Document" request, which writes a new document into your data files and the barrels' delta index so it can be searched straight away. So the bridge is what makes the web interface use your real barrels, ranking and semantic search instead of a separate copy of them in Python.
