# stdcpp: the StateOS stdc++ package for µOS++ III

A full, unchanged copy of `templates/stdcpp` of `micro-os-scaffold` (commit `fe2649f`). Do not edit it here: copy it again.

| Part | In agy |
|---|---|
| `stateos-stdc++/src/future.cc` | In `libcxx.lib`: `std::future`, `std::promise`, `std::packaged_task`, `std::async` |
| `stateos-stdc++/src/emutls.cc` | In `libcxx.lib`: `thread_local` |
| `mtp-stdcpp/suite-*.cpp` | In the test app `app_stdcpp` |
| The other files | Not built. They put objects of the kernel into `std::mutex`, `std::thread` and the semaphores, but an app or a library has no kernel inside. `libcxx/` has the same classes with the functions of the firmware |

`libcxx/tls.cpp` is what the two files need from agy: values for each thread, and work at the end of a thread. Licences: `stateos-stdc++/LICENSE` (MIT), `stateos-stdc++/src/COPYING3` and `COPYING.RUNTIME` (GCC).
