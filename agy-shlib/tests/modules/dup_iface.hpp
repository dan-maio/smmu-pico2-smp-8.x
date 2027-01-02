// Two libraries with a function of the same name: which one is used?
#pragma once
int dup_id();                                  // in libdup_a (1) and in libdup_b (2)
int dup_only_a();                              // 10 + dup_id() of its own library
int dup_only_b();
int dup_user();                                // in libdup_c, which calls dup_id()
template <typename T> T dup_same(T v) { return v + 1; } // in both too, but this is no conflict
