#include "words_iface.hpp"
#include <atomic>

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

static std::atomic<long long> s_hits;        // in virtual memory, as all variables of a library
static std::atomic<int>       s_hits32;
long long hit() { return ++s_hits; }
int hit32() { return ++s_hits32; }

void done(std::counting_semaphore<8>& s) { s.release(); }
void wait_for(std::atomic<int>& a, int old) { a.wait(old); }
std::future<std::string> later(std::string w) {
    return std::async(std::launch::async, [w] {
        if (w.empty()) throw std::invalid_argument("empty word");
        return w + "!";
    });
}
static thread_local int t_own = 100;
int& per_thread() { return t_own; }
static std::atomic<int> s_passed{0};
void pass(int n) {
    s_passed.store(n);
    s_passed.notify_all();
}
int wait_passed(int old) {
    s_passed.wait(old);
    return s_passed.load();
}
}
