/**
 * @file tls.cpp
 * @brief Values for each thread, and work at the end of a thread: thread_local,
 *        std::promise::set_value_at_thread_exit, std::notify_all_at_thread_exit.
 *
 * The firmware keeps one pointer for each thread, to the record below. Only its
 * own thread uses a record, so it needs no lock.
 */
#include <condition_variable>
#include <cstdlib>
#include <mutex>

extern "C" {
void* agy_thread_data(void);
int   agy_thread_set_data(void* data, void (*end)(void*)); ///< 0, or not 0: no place
}

namespace {
struct key { void (*end)(void*); };
struct value { value* next; key* of; void* v; };
struct object { object* next; void (*destroy)(void*); void* at; };

struct record {
    object*                   objects; ///< thread_local objects, the last one made first
    std::__at_thread_exit_elt* at_exit;
    value*                    values;
};

/// The firmware calls it in the thread, after the thread's function.
void end_of_thread(void* p) {
    auto* r = static_cast<record*>(p);
    while (r->objects || r->at_exit) { // a destructor may make new ones
        if (object* o = r->objects) {
            r->objects = o->next;
            o->destroy(o->at);
            std::free(o);
        } else {
            auto* e    = r->at_exit;
            r->at_exit = e->_M_next;
            e->_M_cb(e);
        }
    }
    (void)agy_thread_set_data(nullptr, nullptr);
    while (value* v = r->values) { // at last the memory of the thread_local variables
        r->values = v->next;
        if (v->v && v->of->end) v->of->end(v->v);
        std::free(v);
    }
    std::free(r);
}

/// nullptr: no memory, or no place in the firmware's table
record* mine() {
    auto* r = static_cast<record*>(agy_thread_data());
    if (r) return r;
    r = static_cast<record*>(std::calloc(1, sizeof(record)));
    if (r && agy_thread_set_data(r, end_of_thread) != 0) {
        std::free(r);
        r = nullptr;
    }
    return r;
}
}

extern "C" {

int __gthread_key_create(__gthread_key_t* k, void (*end)(void*)) {
    auto* n = static_cast<key*>(std::malloc(sizeof(key)));
    if (!n) return ENOMEM;
    n->end = end;
    *k     = n;
    return 0;
}

void* __gthread_getspecific(__gthread_key_t k) {
    if (auto* r = static_cast<record*>(agy_thread_data()))
        for (value* v = r->values; v; v = v->next)
            if (v->of == k) return v->v;
    return nullptr;
}

int __gthread_setspecific(__gthread_key_t k, const void* p) {
    record* r = mine();
    if (!r) return ENOMEM;
    for (value* v = r->values; v; v = v->next) {
        if (v->of == k) {
            v->v = const_cast<void*>(p);
            return 0;
        }
    }
    auto* v = static_cast<value*>(std::malloc(sizeof(value)));
    if (!v) return ENOMEM;
    *v        = {r->values, static_cast<key*>(k), const_cast<void*>(p)};
    r->values = v;
    return 0;
}

/// The compiler calls it after the constructor of a thread_local object.
int __cxa_thread_atexit(void (*destroy)(void*), void* at, void*) noexcept {
    record* r = mine();
    auto*   o = r ? static_cast<object*>(std::malloc(sizeof(object))) : nullptr;
    if (!o) return -1;
    *o         = {r->objects, destroy, at};
    r->objects = o;
    return 0;
}

} // extern "C"

namespace std {

void __at_thread_exit(__at_thread_exit_elt* e) {
    record* r = mine();
    if (!r) __throw_system_error(ENOMEM);
    e->_M_next = r->at_exit;
    r->at_exit = e;
}

namespace {
struct notifier final : __at_thread_exit_elt {
    condition_variable* cv;
    mutex*              m;
    static void run(void* p) {
        auto* n = static_cast<notifier*>(static_cast<__at_thread_exit_elt*>(p));
        n->m->unlock();
        n->cv->notify_all();
        delete n;
    }
};
}

void notify_all_at_thread_exit(condition_variable& cv, unique_lock<mutex> lock) {
    unique_ptr<notifier> n(new notifier);
    n->cv    = &cv;
    n->m     = lock.mutex();
    n->_M_cb = notifier::run;
    __at_thread_exit(n.get());
    (void)n.release();
    (void)lock.release();
}

}
