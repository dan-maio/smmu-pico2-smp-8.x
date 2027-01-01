#include "words_iface.hpp"

namespace words {
static std::map<std::string, int> s_words;   // every app gets its own

void add(const std::string& w) {
    if (w.empty()) throw std::invalid_argument("empty word");
    ++s_words[w];
}
int count(const std::string& w) { return s_words.at(w); }
std::vector<std::string> sorted() {
    std::vector<std::string> v;
    for (const auto& e : s_words) v.push_back(e.first);
    return v;
}
void clear() { s_words.clear(); }
}
