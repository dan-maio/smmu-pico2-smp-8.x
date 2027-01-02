/*
 * selftest_sys.hpp - self-test groups that every image runs, the lean ones
 *                    (no PSRAM) too: faults and kill -9; files, pipes and
 *                    redirection. Part of main.cpp (included there, once).
 */

#if ROOT_RV
#define ST_NATIVE(app) app "-riscv.elf"
#define ST_TRAP "ecall"
#define ST_GUEST(app)  app "-arm.elf"
#else
#define ST_NATIVE(app) app "-arm.elf"
#define ST_TRAP "svc"
#define ST_GUEST(app)  app "-riscv.elf"
#endif

static char s_st_msg[176];
#define ST_MSG(...) (std::snprintf (s_st_msg, sizeof s_st_msg, __VA_ARGS__), s_st_msg)

/* Takes every free frame once, so the library compares it with the pattern
 * it had when it was freed: nobody may have written to it meanwhile. */
static void
free_frames_test (const char* after)
{
  tlb_stats_t s0, s1;
  tlb_stats_get (&s0);
  const uint32_t pages = s0.free_frames;
  uint8_t*       m     = static_cast<uint8_t*> (
      tlb_mmap (nullptr, pages * 4096u, TLB_PROT_READ | TLB_PROT_WRITE,
                TLB_MAP_ANON | TLB_MAP_PRIVATE | TLB_MAP_GLOBAL, nullptr, 0u));
  if (m != TLB_MAP_FAILED)
    {
      for (uint32_t i = 0u; i < pages; ++i)
        *reinterpret_cast<volatile uint32_t*> (m + i * 4096u) = i;
      (void)tlb_munmap (m, pages * 4096u);
    }
  tlb_stats_get (&s1);
  static uint32_t seen = 0u;
  const bool      ok   = m != TLB_MAP_FAILED && s1.poison_bad == seen;
  seen                 = s1.poison_bad;
  if (!ok)
    aprintf ("  frame %lu + 0x%lx: 0x%08lx, freed: why %lu, tag 0x%lx\n",
             static_cast<unsigned long> (s1.poison_frame), static_cast<unsigned long> (s1.poison_off),
             static_cast<unsigned long> (s1.poison_val), static_cast<unsigned long> (s1.poison_why),
             static_cast<unsigned long> (s1.poison_tag));
  check (ok, ST_MSG ("no memory was written after it was freed (%s)", after));
}

/* An app that misbehaves (guard/guard.c) is ended, and only it: the same
 * run of the system then goes on, with the process's memory back. */
static void
guard_test (const char* app, bool guest)
{
  char cmd[96];
  if (!need (12, "faults and kill -9", { app }))
    return;
  check (app_run_rc (app, "atomic") == 0,
         ST_MSG ("%s atomic: two threads count in a global without losing any", app));
  check (app_run_rc (app, "mem") == 0,
         ST_MSG ("%s mem: bytes, halfwords and misaligned words in the window, globals, stack", app));
  const uint32_t used0 = blk_used (pool ());
  for (const char* how : { "wild", "bus", "ill", "over", "tover", "tfault" })
    {
#if ROOT_RV
      const bool     over = std::strstr (how, "over") != nullptr;
      const uint32_t hits = s_guard_hits;
#endif
      const int rc = app_run_rc (app, how);
      check (rc == (guest ? -99 : -kSigFault),
             ST_MSG ("%s %s: the fault ends the app (exit %d), not the system", app, how, rc));
#if ROOT_RV
      if (over && !guest) /* caught at once, by the guard: nothing below the stack was written */
        check (s_guard_hits == hits + 1u, ST_MSG ("%s %s: the stack guard stopped it", app, how));
#endif
    }
  for (const char* how : { "spin", "tspin", "sleep" })
    {
      const bool started = run_shell_cmd (ST_MSG ("exec %s %s", app, how)) == 0;
      sysclock.sleep_for (30);
      const uint32_t t0 = static_cast<uint32_t> (sysclock.now ());
      std::snprintf (cmd, sizeof cmd, "kill -9 %s", app);
      (void)run_shell_cmd (cmd);
      const uint32_t ms = static_cast<uint32_t> (sysclock.now ()) - t0;
      check (started && proc_by_name (app) == nullptr && ms < 1000u,
             ST_MSG ("%s %s: kill -9 ends it (%lu ms)", app, how, static_cast<unsigned long> (ms)));
    }
  check (blk_used (pool ()) == used0, "faults and kill -9: all the pool memory came back");
  check (app_run_rc (app, "mem") == 0, ST_MSG ("%s mem: runs again after them", app));
  /* A bad buffer in a file transfer (a privileged native app): the fault
   * comes in the OS, which holds the file system's lock (oswrite, 4 bytes
   * copied) or the card's too (osfile, sectors straight to the card). They
   * come back: the files work after it. */
  if (guest || !need (3, "a fault with the files' locks", { ST_NATIVE ("files") }))
    return;
  for (const char* how : { "oswrite 30000000", "osfile 30000000" })
    {
      const int rc = app_run_rc (app, how);
      check (rc == -kSigFault, ST_MSG ("%s %s: a fault in a file transfer ends it (exit %d)", app, how, rc));
    }
  /* The check of the pointer ends both apps before the card is used. So the
   * restart of the card that follows a fault in a transfer is asked for here:
   * the next transfer does it, with the card's lock held. */
  tlb_sd_reset_req = 1u;
  const int rc = app_run_rc (ST_NATIVE ("files"));
  check (rc == 0 && tlb_sd_reset_req == 0u, ST_MSG ("files work after it (%d failed)", rc));
  (void)run_shell_cmd ("rm GUARD.TMP");
}

/* Runs a command line, waits for all of it; the exit code of the process
 * whose first argument is `arg` (-999: it did not start). */
static int
line_rc (const char* line, const char* arg)
{
  if (run_shell_cmd (line) != 0)
    {
      (void)run_shell_cmd ("wait");
      return -999;
    }
  int rc = -999;
  for (unsigned i = 0u; i < kMaxProcSlots; ++i)
    {
      proc_slot_t* p = proc_at (i);
      if (!p->active || p->args.argc < 2u || std::strcmp (p->args.argv[1], arg) != 0)
        continue;
      for (unsigned t = 0u; !p->done && t < 4000u; ++t)
        sysclock.sleep_for (5);
      rc = p->done ? static_cast<int> (p->exit_code) : -998;
    }
  (void)run_shell_cmd (rc == -998 ? "kill -9 all" : "wait");
  return rc;
}

static uint32_t
st_file (const char* name, char* b, uint32_t cap)
{
  uint32_t n = 0u;
  if ((fs_lock{}, fat32_read_file (&g_fs, name, b, cap - 1u, &n)) != 0)
    n = 0u;
  b[n] = '\0';
  return n;
}

static void
files_test (const char* app, bool guest)
{
  if (!need (4, "files and pipes", { app }))
    return;
  int rc = app_run_rc (app);
  check (rc == 0, ST_MSG ("%s: open, read, write, lseek, append, unlink, pipe, madvise (%d failed)", app, rc));
  for (const char* how : { "puts", "wfile", "open" })
    {
      rc = app_run_rc (app, how);
      /* a guest: -99, if its supervisor reads the pointer first (puts) */
      check (guest ? rc == -kSigKill || rc == -99 : rc == -kSigFault,
             ST_MSG ("%s %s: a bad pointer given to the OS ends the app (exit %d)", app, how, rc));
    }
  /* A guest in user mode: a pointer to the OS's memory (valid, not its own) too;
   * kputs its supervisor checks, kwfile Core 0. */
  for (const char* how : { guest ? "kputs" : nullptr, guest ? "kwfile" : nullptr })
    if (how != nullptr)
      {
        rc = app_run_rc (app, how, "-u");
        check (rc == -kSigKill || rc == -99,
               ST_MSG ("%s -u %s: a pointer to the OS's memory ends it (exit %d)", app, how, rc));
      }
}

static void
redir_test (void)
{
#define ST_N ST_NATIVE ("files")
#define ST_G ST_GUEST ("files")
  if (!need (10, "redirection and pipes", { ST_N, ST_G }))
    return;
  const uint32_t used0 = blk_used (pool ());
  char           a[96], b[96];
  check (line_rc ("exec " ST_N " gen 300 > ST1.TXT", "gen") == 0, "sh: exec app > file");
  check (line_rc ("exec " ST_N " sum < ST1.TXT > ST2.TXT", "sum") == 300,
         "sh: exec app < file > file (300 lines)");
  check (line_rc ("exec " ST_N " gen 300 | " ST_N " sum > ST3.TXT", "sum") == 300,
         "sh: exec app | app > file (native, native)");
  check (st_file ("ST2.TXT", a, sizeof a) > 20u && st_file ("ST3.TXT", b, sizeof b) > 20u
             && std::strcmp (a, b) == 0,
         "sh: the same bytes through the pipe as through the file");
  check (line_rc ("exec " ST_G " gen 300 | " ST_N " sum > ST3.TXT", "sum") == 300
             && st_file ("ST3.TXT", b, sizeof b) > 20u && std::strcmp (a, b) == 0,
         "sh: guest | native: the same bytes");
  check (line_rc ("exec " ST_N " gen 300 | " ST_G " sum > ST3.TXT", "sum") == 300
             && st_file ("ST3.TXT", b, sizeof b) > 20u && std::strcmp (a, b) == 0,
         "sh: native | guest: the same bytes");
  check (line_rc ("cat ST1.TXT | " ST_G " upper | " ST_N " sum", "sum") == 300,
         "sh: cat file | guest | native");
  bool ok = run_shell_cmd ("echo one > ST2.TXT") == 0 && run_shell_cmd ("echo two >> ST2.TXT") == 0;
  st_file ("ST2.TXT", a, sizeof a);
  const char* one = std::strstr (a, "one\n");
  check (ok && one != nullptr && std::strstr (one, "two\n") != nullptr, "sh: echo > file, echo >> file");
  /* The reader is killed: its writer sees EPIPE and stops, or ends. */
  ok = run_shell_cmd ("exec " ST_N " gen 1000000 | " ST_N " sum") == 0;
  sysclock.sleep_for (50);
  for (unsigned i = 0u; ok && i < kMaxProcSlots; ++i)
    if (proc_at (i)->active && proc_at (i)->args.argc >= 2u
        && std::strcmp (proc_at (i)->args.argv[1], "sum") == 0)
      ok = run_shell_cmd (ST_MSG ("kill -9 %lu", static_cast<unsigned long> (proc_at (i)->pid))) != -999;
  ok = ok && proc_active_count () <= 1u && run_shell_cmd ("kill -9 all") != -999;
  check (ok && proc_active_count () == 0u, "sh: kill -9 of a pipe's reader, then of its writer");
  (void)run_shell_cmd ("rm ST*.TXT");
  check (blk_used (pool ()) == used0 && fat32_open_count () == 0u,
         "sh: no open file or pipe is left");
#undef ST_N
#undef ST_G
}

/* Core 1 to the guest ISA and back, many times. It is reset while its idle
 * thread runs, and that takes the kernel lock for moments: a switch that
 * does not mind it stops the system here (the last line is the "..." one).
 * The reset would come at the same moment of Core 1's tick each time, so it
 * is moved in small steps over a whole one. */
static void
core1_switch_test (void)
{
  constexpr unsigned kTurns = 300u;
  shprintf ("  Core 1: %u switches to the guest ISA and back ...\n", kTurns);
  const uint32_t t0 = static_cast<uint32_t> (sysclock.now ());
  unsigned       n  = 0u;
  s_switch_quiet    = true;
  while (n < kTurns)
    {
      s_switch_wait = app_cpu_hz () / 1000u / kTurns * n;
      if (core1_enter_guest () != 0)
        break;
      core1_leave_guest ();
      n++;
    }
  s_switch_wait  = 0u;
  s_switch_quiet = false;
  check (n == kTurns && !g_core1_is_guest && scheduler::cpu_online (1u),
         ST_MSG ("Core 1 switched to the guest ISA and back %u times (%lu ms)", n,
                 static_cast<unsigned long> (static_cast<uint32_t> (sysclock.now ()) - t0)));
}

/* A guest on Core 1 leaves Core 0 no idle time (its proxy only yields): a
 * native app must still get its second thread back and end. */
static void
join_beside_guest_test (void)
{
  if (!need (1, "two threads beside a guest", { ST_NATIVE ("guard"), ST_GUEST ("guard") }))
    return;
  bool     ok = run_shell_cmd ("exec " ST_GUEST ("guard") " sleep") == 0
            && run_shell_cmd ("exec " ST_NATIVE ("guard") " atomic") == 0;
  uint32_t ms = 0u;
  for (proc_slot_t* p = proc_by_name (ST_NATIVE ("guard")); ok && p && !p->done && ms < 5000u; ms += 5u)
    sysclock.sleep_for (5);
  const proc_slot_t* p = proc_by_name (ST_NATIVE ("guard"));
  ok = ok && p != nullptr && p->done && p->exit_code == 0;
  (void)run_shell_cmd ("kill -9 all");
  check (ok, ST_MSG ("a native app's second thread is joined beside a guest (%lu ms)",
                     static_cast<unsigned long> (ms)));
}

/* More pages than frames, used by a thread on each core at once: the page
 * I/O of one runs while the other goes on (tlb_prepare_l). Each thread counts
 * in its own word of the shared pages and maps, fills, checks and unmaps
 * pages of its own. Nothing may be lost, and nothing left behind. */
struct swap_race_t
{
  uint8_t*          base;
  uint32_t          pages, t_end;
  uint32_t          ops[2], bad[2], cpus[2];
  uint16_t*         tally[2];
  volatile uint32_t done;
};
static swap_race_t* s_race;

static void
swap_race_run (unsigned id)
{
  swap_race_t& r = *s_race;
  uint32_t     x = 0x9E3779B9u * (id + 1u);
  while (static_cast<int32_t> (r.t_end - static_cast<uint32_t> (sysclock.now ())) > 0)
    {
      x ^= x << 13, x ^= x >> 17, x ^= x << 5;
      const uint32_t     pg = x % r.pages;
      volatile uint32_t* w
          = reinterpret_cast<volatile uint32_t*> (r.base + pg * 4096u) + 256u * (x >> 30) + id;
      if ((x >> 30) == 0u)
        {
          if (*w != r.tally[id][pg])
            r.bad[id]++;
          *w = ++r.tally[id][pg];
        }
      else if (*w != 0u) /* never written */
        r.bad[id]++;
      if ((r.ops[id]++ & 31u) == 0u)
        {
          r.cpus[id] |= 1u << (port_cpu_id () & 1u);
          void* m = tlb_mmap (nullptr, 8192u, TLB_PROT_READ | TLB_PROT_WRITE,
                              TLB_MAP_ANON | TLB_MAP_PRIVATE | TLB_MAP_GLOBAL, nullptr, 0u);
          if (m == TLB_MAP_FAILED)
            {
              r.bad[id]++;
              continue;
            }
          volatile uint32_t* q = static_cast<volatile uint32_t*> (m);
          if (q[0] != 0u || q[1024] != 0u) /* new pages are zeros */
            r.bad[id]++;
          q[0]    = x;
          q[1024] = ~x;
          if (q[0] != x || q[1024] != ~x || tlb_munmap (m, 8192u) != 0)
            r.bad[id]++;
        }
    }
  r.done = r.done + 1u;
}

static void
swap_race_test (void)
{
  tlb_stats_t s0, s1;
  tlb_stats_get (&s0);
  const uint32_t pages = kArenaFrames + 32u;
  const uint32_t bytes = sizeof (swap_race_t) + 4u * pages;
  uint8_t*       mem   = static_cast<uint8_t*> (std::calloc (1u, bytes));
  uint8_t*       stk   = static_cast<uint8_t*> (std::malloc (3072u));
  void* m = tlb_mmap (nullptr, pages * 4096u, TLB_PROT_READ | TLB_PROT_WRITE,
                      TLB_MAP_ANON | TLB_MAP_PRIVATE | TLB_MAP_GLOBAL, nullptr, 0u);
  if (mem == nullptr || stk == nullptr || m == TLB_MAP_FAILED)
    check (false, "swap on both cores at once: memory for the test");
  else
    {
      s_race           = reinterpret_cast<swap_race_t*> (mem);
      s_race->base     = static_cast<uint8_t*> (m);
      s_race->pages    = pages;
      s_race->tally[0] = reinterpret_cast<uint16_t*> (mem + sizeof (swap_race_t));
      s_race->tally[1] = s_race->tally[0] + pages;
      s_race->t_end    = static_cast<uint32_t> (sysclock.now ()) + 2000u;
      thread::attributes at;
      at.th_stack_address    = stk;
      at.th_stack_size_bytes = 3072u;
      {
        thread t (
            "swap-race",
            [] (void*) -> void* {
              swap_race_run (1u);
              return nullptr;
            },
            nullptr, at);
        swap_race_run (0u);
        (void)t.join ();
      }
      swap_race_t& r = *s_race;
      for (uint32_t pg = 0u; pg < pages; ++pg)
        for (unsigned id = 0u; id < 2u; ++id)
          if (reinterpret_cast<volatile uint32_t*> (r.base + pg * 4096u)[id] != r.tally[id][pg])
            r.bad[id]++;
      tlb_stats_get (&s1);
      aprintf ("  swap on both cores: %lu + %lu accesses, %lu pages read (%lu with the lock free), "
               "%lu written\n",
               static_cast<unsigned long> (r.ops[0]), static_cast<unsigned long> (r.ops[1]),
               static_cast<unsigned long> (s1.swap_ins - s0.swap_ins),
               static_cast<unsigned long> (s1.unlocked_ins - s0.unlocked_ins),
               static_cast<unsigned long> (s1.swap_outs - s0.swap_outs));
      check (r.done == 2u && r.bad[0] == 0u && r.bad[1] == 0u && r.ops[0] > 100u && r.ops[1] > 100u,
             ST_MSG ("swap on both cores at once: every count is right (%lu wrong)",
                     static_cast<unsigned long> (r.bad[0] + r.bad[1])));
      check (s1.unlocked_ins != s0.unlocked_ins, "swap on both cores at once: pages read with the lock free");
    }
  if (m != TLB_MAP_FAILED)
    (void)tlb_munmap (m, pages * 4096u);
  std::free (mem);
  std::free (stk);
  tlb_stats_get (&s1);
  check (s1.used_swap_slots == s0.used_swap_slots && s1.free_frames == s0.free_frames
             && tlb_frames_check () == 0u,
         "swap on both cores at once: frames and swap slots all back, tables consistent");
  /* What could never fit is refused by mmap, not by a fault later. */
  const uint32_t most = (s1.max_swap_slots - s1.used_swap_slots + kArenaFrames) << 12;
  void*          big  = tlb_mmap (nullptr, most + 4096u, TLB_PROT_READ | TLB_PROT_WRITE,
                                  TLB_MAP_ANON | TLB_MAP_PRIVATE | TLB_MAP_GLOBAL, nullptr, 0u);
  check (big == TLB_MAP_FAILED, "mmap: more than swap and frames together is refused");
  if (big != TLB_MAP_FAILED)
    (void)tlb_munmap (big, most + 4096u);
}

#if USER_MODE
/* User mode (exec -u): the same apps work without privilege; what they may
 * not touch ends them, and stays as it was. */
static void
user_test (void)
{
#define ST_G ST_NATIVE ("guard")
#define ST_F ST_NATIVE ("files")
  if (!need (31, "user mode", { ST_G, ST_F }))
    return;
  static volatile uint32_t probe[64];
  char                     a[32];
  const uint32_t           used0 = blk_used (pool ());
  probe[32]                      = 0x600DF00Du;
  auto arg = [&a] (const char* how, uint32_t at) {
    std::snprintf (a, sizeof a, "%s %lx", how, static_cast<unsigned long> (at));
    return a;
  };
  const uint32_t mine = addr_of (&probe[32]);
  int            rc   = app_run_rc (ST_G, arg ("poke", mine));
  check (rc == 0 && probe[32] == 0xBADC0DEu, "user mode: without it, an app can write to the OS's memory");
  probe[32] = 0x600DF00Du;
  check (app_run_rc (ST_G, "mem", "-u") == 0, "user mode: " ST_G " mem works in it");
  check (app_run_rc (ST_G, "atomic", "-u") == 0, "user mode: " ST_G " atomic works in it");
  char ax[16];
  (void)run_shell_cmd ("rm GUARD.AX");
  check (app_run_rc (ST_G, "heap", "-u") == 0 && st_file ("GUARD.AX", ax, sizeof ax) == 6u,
         "user mode: malloc, calloc, realloc, a bigger heap, free, atexit");
  (void)run_shell_cmd ("rm GUARD.AX");
  /* C++: constructors, new, delete, destructors; exceptions and RTTI
   * (cppeh; RISC-V: thrown across library modules, eh-cppeh-ehx). */
  for (const char* cxx : { ST_NATIVE ("sh-cppsh"), ROOT_RV ? "eh-cppeh-ehx-riscv.elf" : "cppdemo-arm.elf",
                           ROOT_RV ? nullptr : "cppeh-arm.elf" })
    if (cxx != nullptr && need (1, "user mode, C++", { cxx }))
      {
        rc = app_run_rc (cxx, nullptr, "-u");
        check (rc == 0, ST_MSG ("user mode: %s (C++): %d", cxx, rc));
      }
  if (need (1, "user mode, the µOS++ API", { ST_NATIVE ("uosapi") }))
    {
      rc = app_run_rc (ST_NATIVE ("uosapi"), nullptr, "-u");
      check (rc == 0, ST_MSG ("user mode: " ST_NATIVE ("uosapi") " (the µOS++ API through the fault gate): %d", rc));
    }
  rc = app_run_rc (ST_F, nullptr, "-u");
  check (rc == 0, ST_MSG ("user mode: " ST_F " works in it (%d failed)", rc));
  check (line_rc ("exec -u " ST_F " gen 300 > ST1.TXT", "gen") == 0
             && line_rc ("exec -u " ST_F " sum < ST1.TXT", "sum") == 300,
         "user mode: redirection, and the exit code");
  (void)run_shell_cmd ("rm ST*.TXT");
  for (const char* how : { "wild", "bus", "ill", "over", "tover", "tfault", "spjump", ROOT_RV ? nullptr : "spblk" })
    {
      if (how == nullptr)
        continue;
      rc = app_run_rc (ST_G, how, "-u");
      check (rc == -kSigFault, ST_MSG ("user mode: %s: the fault ends the app (exit %d)", how, rc));
    }
  rc = app_run_rc (ST_G, "thread", "-u");
  check (rc == 0, ST_MSG ("user mode: a second thread, sys_atomic_add from both (exit %d)", rc));
  for (const char* how : { "peek", "poke", "osread", "osvread", "osadd", "oswrite", ST_TRAP, "priv", "sp" })
    {
      rc = app_run_rc (ST_G, arg (how, mine), "-u");
      check ((rc == -kSigFault || (ROOT_RV && std::strcmp (how, "sp") == 0 && rc == 0))
                 && probe[32] == 0x600DF00Du,
             ST_MSG ("user mode: %s at the OS's memory: ended (exit %d), nothing changed", how, rc));
    }
  struct
  {
    const char* what;
    uint32_t    at;
  } const other[] = { { "a peripheral (UART0)", 0x40070018u }, { ROOT_RV ? "the PSRAM of others" : "the MPU", ROOT_RV ? 0x11400000u : 0xE000ED94u },
                      { "the SIO", 0xD0000000u }, { "the boot ROM", 0x00000010u } };
  for (const auto& o : other)
    {
      rc = app_run_rc (ST_G, arg ("peek", o.at), "-u");
      check (rc == -kSigFault, ST_MSG ("user mode: a read of %s: ended (exit %d)", o.what, rc));
    }
  /* The exit code of one app while others run (the shell's "wait" would wait
   * for those too). */
  auto beside = [] (const char* app, const char* args) {
    if (run_shell_cmd (ST_MSG ("exec -u %s %s", app, args)) != 0)
      return -999;
    const proc_slot_t* q = nullptr;
    for (unsigned i = 0u; i < kMaxProcSlots; ++i)
      if (proc_at (i)->active && proc_at (i)->user != nullptr
          && proc_at (i)->args.argc > 2u && std::strcmp (proc_at (i)->name, app) == 0)
        q = proc_at (i);
    for (unsigned t = 0u; q != nullptr && !q->done && t < 2000u; ++t)
      sysclock.sleep_for (5);
    return q != nullptr && q->done ? static_cast<int> (q->exit_code) : -998;
  };
  /* Another app's stack, while that one runs. */
  bool               ok = run_shell_cmd ("exec " ST_F " gen 1000000 > ST1.TXT") == 0;
  const proc_slot_t* o  = proc_by_name (ST_F);
  rc = ok && o != nullptr ? beside (ST_G, arg ("poke", addr_of (o->stack_lo) + 64u)) : 0;
  check (rc == -kSigFault, ST_MSG ("user mode: another app's stack: ended (exit %d)", rc));
  (void)run_shell_cmd ("kill -9 all");
  (void)run_shell_cmd ("rm ST*.TXT");
  for (const char* how : { "spin", "sleep" })
    {
      ok = run_shell_cmd (ST_MSG ("exec -u " ST_G " %s", how)) == 0;
      sysclock.sleep_for (30);
      (void)run_shell_cmd ("kill -9 " ST_G);
      check (ok && proc_by_name (ST_G) == nullptr, ST_MSG ("user mode: %s: kill -9 ends it", how));
    }
  /* Several at once, with and without privilege, on both cores: each switch
   * changes the MPU and the privilege. */
  unsigned bad = 0u;
  int      why = 0; /* the first failure: 1, 2 the exec of a spinner; else the exit code of the third */
  for (unsigned n = 0u; n < 20u; ++n)
    {
      const int e1 = run_shell_cmd ("exec -u " ST_G " spin");
      const int e2 = e1 == 0 ? run_shell_cmd ("exec " ST_G " spin") : 0;
      rc           = e1 == 0 && e2 == 0 ? beside (ST_F, "gen 50") : 0;
      ok           = e1 == 0 && e2 == 0 && rc == 0;
      if (!ok && bad == 0u)
        why = e1 != 0 ? 1 : e2 != 0 ? 2 : rc;
      (void)run_shell_cmd ("kill -9 all");
      bad += ok ? 0u : 1u;
    }
  check (bad == 0u && g_user_procs == 0u,
         ST_MSG ("user mode: 20 times three apps at once (%u failed, the first: %d)", bad, why));
  check (blk_used (pool ()) == used0 && probe[32] == 0x600DF00Du, "user mode: all the pool memory came back");
  /* A guest in user mode: its supervisor's MPU/PMP and gate. */
  if (need (6, "user mode, a guest", { ST_GUEST ("guard") }))
    {
      for (const char* how : { "mem", "atomic" })
        {
          rc = app_run_rc (ST_GUEST ("guard"), how, "-u");
          check (rc == 0, ST_MSG ("user mode: a guest's %s works in it (exit %d; fault %lx at %lx, va %lx, insn %lx)",
                                  how, rc, static_cast<unsigned long> (GUEST_BRIDGE->bad_mcause),
                                  static_cast<unsigned long> (GUEST_BRIDGE->bad_mepc),
                                  static_cast<unsigned long> (GUEST_BRIDGE->bad_va),
                                  static_cast<unsigned long> (GUEST_BRIDGE->bad_insn)));
        }
      for (const char* how : { "wild", "over" })
        {
          rc = app_run_rc (ST_GUEST ("guard"), how, "-u");
          check (rc == -99, ST_MSG ("user mode: a guest's %s ends it (exit %d)", how, rc));
        }
      rc = app_run_rc (ST_GUEST ("guard"), arg ("poke", mine), "-u");
      check (rc == -99 && probe[32] == 0x600DF00Du, ST_MSG ("user mode: a guest's poke at the OS: ended (exit %d), nothing changed", rc));
      rc = app_run_rc (ST_GUEST ("guard"), arg ("peek", 0x40070018u), "-u");
      check (rc == -99, ST_MSG ("user mode: a guest's read of a peripheral: ended (exit %d)", rc));
    }
  /* A C++ guest in user mode: constructors, new, delete, exceptions, RTTI;
   * the runtime runs in its thread, what uses the supervisor's data through
   * the gate. A guest with libraries: their window is its too; its heap
   * grows from Core 0 until none is left (oom), then new ends it (exit -1). */
  for (const char* cxx : { ROOT_RV ? "cppdemo-arm.elf" : nullptr, ROOT_RV ? "cppeh-arm.elf" : "cppeh-riscv.elf" })
    if (cxx != nullptr && need (1, "user mode, a C++ guest", { cxx }))
      {
        rc = app_run_rc (cxx, nullptr, "-u");
        check (rc == 0, ST_MSG ("user mode: the C++ guest %s works in it (exit %d)", cxx, rc));
      }
  if (const char* ehx = ROOT_RV ? "eh-cppeh-ehx-arm.elf" : "eh-cppeh-ehx-riscv.elf";
      need (1, "user mode, a guest with libraries", { ehx }))
    {
      rc = app_run_rc (ehx, nullptr, "-u");
      check (rc == 0, ST_MSG ("user mode: the guest %s with libraries works in it (exit %d)", ehx, rc));
      const uint32_t g0 = g_guest_heap_grows;
      rc                = app_run_rc (ehx, "oom", "-u");
      check (rc == -1 && g_guest_heap_grows - g0 >= 2u,
             ST_MSG ("user mode: %s oom: its heap grew (%lu regions), then new ended it (exit %d)", ehx,
                     static_cast<unsigned long> (g_guest_heap_grows - g0), rc));
    }
#undef ST_F
#undef ST_G
}
#endif

static void
maps_test (void)
{
  if (!need (1, "maps", { ST_NATIVE ("guard") }))
    return;
  const bool on = run_shell_cmd ("exec " ST_NATIVE ("guard") " sleep") == 0;
  const int  rc = run_shell_cmd ("maps " ST_NATIVE ("guard"));
  (void)run_shell_cmd ("kill -9 all");
  check (on && rc == 0 && run_shell_cmd ("maps nobody") != 0, "cmd: maps (the memory of a process)");
}

static void
sys_selftest (void)
{
  free_frames_test ("before");
  guard_test (ST_NATIVE ("guard"), false);
  free_frames_test ("faults, native");
  guard_test (ST_GUEST ("guard"), true);
  free_frames_test ("faults, guest");
  files_test (ST_NATIVE ("files"), false);
  files_test (ST_GUEST ("files"), true);
  free_frames_test ("files");
  redir_test ();
  free_frames_test ("pipes");
#if USER_MODE
  user_test ();
  free_frames_test ("user mode");
#endif
  maps_test ();
  join_beside_guest_test ();
  core1_switch_test ();
  swap_race_test ();
  free_frames_test ("swap");
}
