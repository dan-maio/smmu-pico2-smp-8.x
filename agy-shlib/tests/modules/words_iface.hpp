#pragma once
#include <atomic>
#include <future>
#include <map>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <vector>

// A shared library that uses libcxx.lib too, with std:: types in its functions.
namespace words {
void add(const std::string& w);              // counts the word, for this app only
int  count(const std::string& w);            // std::out_of_range if it is not there
std::vector<std::string> sorted();           // all words, in order
void clear();
long long hit();                             // std::atomic in a library: how many calls so far
int       hit32();
void done(std::counting_semaphore<8>& s);    // wakes a thread of the app
void wait_for(std::atomic<int>& a, int old); // waits until the app changes it
void pass(int n);                            // sets a variable of the library ...
std::future<std::string> later(std::string w); // std::async in the library; std::invalid_argument for ""
int& per_thread();                           // a thread_local of the library, 100 at first
int  wait_passed(int old);                   // ... and waits until it is not old: gives the new one
}
