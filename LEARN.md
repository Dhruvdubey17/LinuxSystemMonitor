# Learn It All: Linux System Monitor

A complete study guide for this project. It assumes you are comfortable with
basic C++ (variables, functions, classes, loops) but wants to explain every
non-obvious detail so you can defend the whole thing in an interview.

Read it top to bottom once. After that, use the table of contents to revise
single topics.

## Table of contents

1. [The 30 second pitch](#1-the-30-second-pitch)
2. [What the project does and the data flow](#2-what-the-project-does-and-the-data-flow)
3. [Background: Prometheus and the pull model](#3-background-prometheus-and-the-pull-model)
4. [Background: /proc and /sys](#4-background-proc-and-sys)
5. [The kernel files we read, one by one](#5-the-kernel-files-we-read-one-by-one)
6. [Code walkthrough part 1: the metric model](#6-code-walkthrough-part-1-the-metric-model)
7. [Code walkthrough part 2: the registry and threads](#7-code-walkthrough-part-2-the-registry-and-threads)
8. [Code walkthrough part 3: rendering and helpers](#8-code-walkthrough-part-3-rendering-and-helpers)
9. [Code walkthrough part 4: the collectors](#9-code-walkthrough-part-4-the-collectors)
10. [Code walkthrough part 5: the HTTP server and sockets](#10-code-walkthrough-part-5-the-http-server-and-sockets)
11. [Code walkthrough part 6: signals and shutdown](#11-code-walkthrough-part-6-signals-and-shutdown)
12. [Code walkthrough part 7: the self test](#12-code-walkthrough-part-7-the-self-test)
13. [Code walkthrough part 8: main and wiring](#13-code-walkthrough-part-8-main-and-wiring)
14. [The concurrency model in depth](#14-the-concurrency-model-in-depth)
15. [Error handling philosophy](#15-error-handling-philosophy)
16. [Design decisions and tradeoffs](#16-design-decisions-and-tradeoffs)
17. [Limitations and how I would harden it](#17-limitations-and-how-i-would-harden-it)
18. [C++ concepts cheat sheet](#18-c-concepts-cheat-sheet)
19. [Likely interview questions with answers](#19-likely-interview-questions-with-answers)
20. [Build, run, test, deploy](#20-build-run-test-deploy)
21. [Glossary](#21-glossary)

---

## 1. The 30 second pitch

"It is a Prometheus exporter written in a single C++17 file. It reads Linux
host telemetry straight from the kernel files under /proc and /sys, so there is
no dependency on any monitoring agent. Each subsystem (CPU, memory, disk, and
so on) is polled by its own thread on a fixed interval. The threads write into
a shared, mutex protected registry. A small HTTP server exposes the current
values at /metrics in the Prometheus text format, and it handles each scrape on
its own thread. The metric names match node_exporter, so it drops straight into
existing dashboards and alerts. No external libraries, just libc and pthreads."

That paragraph alone hits: systems programming, the /proc and /sys interface,
multithreading, synchronization, sockets and HTTP, and the Prometheus
ecosystem. Everything below is the detail behind each phrase.

---

## 2. What the project does and the data flow

The job of the program is simple to state: expose the machine's health as
numbers that a monitoring system can read.

The data flows in one direction:

```
  kernel files            our code                         over the network
  ------------            --------                         ----------------
  /proc/stat      \
  /proc/meminfo    \      collector functions              Prometheus server
  /proc/loadavg     >---> parse text into Metric  --+       scrapes GET /metrics
  /proc/net/dev    /      objects                    \      every few seconds
  /proc/diskstats /                                    \
  /sys/...       /        poller threads call            > HTTP server renders
                          collectors on a timer            the registry to text
                          and store results in
                          a shared Registry  <-------------/  (reads registry)
```

Two groups of threads:

- **Poller threads.** One per collector. Each wakes up on its interval, calls
  its collector function, and stores the returned metrics in the registry. This
  is the "write" side.
- **HTTP handler threads.** One spawned per incoming scrape. Each reads the
  registry, turns it into text, and writes the HTTP response. This is the
  "read" side.

The registry is the shared state between them, protected by a mutex.

The key design idea: **reading the kernel files and answering a scrape are
decoupled**. A scrape never waits for a file read, because the pollers already
did the reading and left the latest numbers in the registry.

---

## 3. Background: Prometheus and the pull model

You must be able to explain Prometheus at a whiteboard.

### What Prometheus is

Prometheus is a monitoring system and time series database. It stores metrics
as `(metric name, labels, timestamp, value)`. Every value is a 64 bit float
(this matters later, see section 16).

### Pull, not push

Prometheus uses a **pull model**. The Prometheus server reaches out and
"scrapes" each target over HTTP on a schedule (the scrape interval, often 15
seconds). The target does not push data anywhere. Our program is a **target**
(also called an **exporter**): it just sits there and answers HTTP GET
/metrics.

Why pull is nice: the server controls the load, it can tell instantly if a
target is down (the scrape fails), and targets stay dumb and stateless.

An **exporter** is a program that translates some system's state into the
Prometheus format. `node_exporter` is the standard one for Linux host metrics.
This project is a from scratch, slimmed down node_exporter.

### The exposition format

This is the plain text our /metrics endpoint returns. Example:

```
# HELP node_load1 Load average over 1 minute(s).
# TYPE node_load1 gauge
node_load1 0.3
# HELP node_cpu_seconds_total Seconds each CPU spent in each mode.
# TYPE node_cpu_seconds_total counter
node_cpu_seconds_total{cpu="0",mode="user"} 0.6
```

Rules you should know:

- `# HELP <name> <text>` is a human description. One per metric name.
- `# TYPE <name> <type>` declares the type: counter, gauge, histogram,
  summary, or untyped.
- A sample line is `name{label="value",...} number`. Labels are optional. An
  optional timestamp can follow the number; we omit it, so Prometheus stamps
  the sample with the scrape time.
- The HTTP `Content-Type` is `text/plain; version=0.0.4; charset=utf-8`. That
  version string tells Prometheus which format spec to expect.

### Metric types

You only need two of them for this project, but know all four:

- **Counter.** A number that only goes up (until the process restarts). Example:
  total bytes received, total CPU seconds. You almost never graph the raw
  counter, you graph its `rate()` (per second increase). Convention: the name
  ends in `_total`.
- **Gauge.** A number that goes up and down. Example: memory free right now,
  temperature, load average.
- **Histogram** and **Summary.** For distributions (request latencies and
  such). We do not use these. If asked, say histograms bucket observations and
  expose `_bucket`, `_sum`, `_count`.

Why the distinction matters: a counter can reset to zero on reboot.
Prometheus's `rate()` function knows to handle that reset. If you mislabel a
counter as a gauge, `rate()` math breaks. So picking the right type is not
cosmetic.

### Naming conventions

Prometheus has strong conventions and we follow them:

- Use base units: **seconds** (not milliseconds), **bytes** (not kilobytes).
  That is why we convert disk I/O time from milliseconds to seconds and memory
  from kB to bytes.
- Suffix the unit: `_seconds`, `_bytes`.
- Suffix counters with `_total`.
- A metric name must match `[a-zA-Z_:][a-zA-Z0-9_:]*`. Colons are reserved for
  user recording rules, so exporters do not use them. This is why we sanitize
  meminfo keys like `Active(anon)` into `Active_anon_`.
- Label names must match `[a-zA-Z_][a-zA-Z0-9_]*`. Label values can be any UTF-8
  and just need escaping.

Because we copy node_exporter's exact names (`node_cpu_seconds_total`,
`node_memory_MemTotal_bytes`, and so on), any dashboard or alert built for
node_exporter works against our exporter without changes. That is the
"drop-in scrape target" claim.

---

## 4. Background: /proc and /sys

These are **virtual filesystems**. The files do not exist on disk. When you
read one, the kernel generates the content on the spot. This is the Linux way
of exposing kernel and process state as plain text you can `cat`.

- **procfs** (mounted at `/proc`). Started as per process info (each process has
  `/proc/<pid>/`), grew to hold system wide stats too: `/proc/stat`,
  `/proc/meminfo`, and so on.
- **sysfs** (mounted at `/sys`). Newer, more structured. Exposes devices,
  drivers, and kernel objects, usually one value per file. Example:
  `/sys/class/thermal/thermal_zone0/temp`.

Two practical consequences that show up in the code:

1. These files report a size of 0 from `stat`, because their length is not
   known until generated. So you cannot pre-size a buffer from the file size.
   You must read until end of file. Our `read_file` uses `ss << f.rdbuf()`
   which streams until EOF, so this is handled.
2. They only exist on Linux. On a Mac or in a container without them mounted,
   opening the file fails. Every collector treats a missing file as "return
   nothing", so the program runs anywhere and simply omits data it cannot read.
   That is also what lets the self test run on a Mac against fixture files.

---

## 5. The kernel files we read, one by one

For each file: what it looks like, what we take from it, and the gotchas.

### /proc/stat (CPU and process counters)

```
cpu  100 20 30 4000 50 0 5 0 0 0
cpu0 60 10 15 2000 25 0 3 0 0 0
cpu1 40 10 15 2000 25 0 2 0 0 0
ctxt 123456
btime 1700000000
processes 7890
procs_running 2
procs_blocked 1
```

- Lines starting with `cpu` then a number are per core. The first `cpu ` line
  (no number) is the sum of all cores. We skip the sum and emit per core, which
  is what node_exporter does. The columns are time spent in each mode:
  user, nice, system, idle, iowait, irq, softirq, steal, guest, guest_nice.
- **The numbers are in USER_HZ ticks, not seconds.** USER_HZ is almost always
  100, meaning 100 ticks per second. We read it at runtime with
  `sysconf(_SC_CLK_TCK)` and divide, giving `node_cpu_seconds_total`. Historic
  name for a tick is a "jiffy".
- `ctxt` is total context switches, `btime` is the boot time as a Unix
  timestamp, `processes` is total forks since boot, `procs_running` and
  `procs_blocked` are current process counts.

Interview gotcha: "why divide by 100?" Because the kernel reports CPU time in
clock ticks and Prometheus wants base unit seconds. Do not hardcode 100, ask
the system with sysconf, since it can differ.

### /proc/meminfo (memory)

```
MemTotal:       16333764 kB
MemFree:         1000000 kB
...
HugePages_Total:       0
```

- Each line is `Key: value [unit]`. Almost all values carry the unit `kB`.
- **Gotcha: that "kB" actually means kibibytes, 1024 bytes, not 1000.** We
  multiply by 1024 to get bytes, and name the metric `_bytes`.
- A few lines (like `HugePages_Total`) have no unit. We leave those as raw
  numbers with no `_bytes` suffix.
- Some keys contain characters that are illegal in a metric name, like
  `Active(anon)`. We run the key through `sane()` to replace anything outside
  `[a-zA-Z0-9_]` with `_`.

### /proc/loadavg (load average)

```
0.30 0.25 0.20 1/234 5678
```

The first three numbers are the 1, 5, and 15 minute load averages. We emit
those as gauges. The `1/234` is running/total kernel schedulable entities and
`5678` is the last PID created. We ignore both (process counts come from
/proc/stat instead).

### /proc/net/dev (network per interface)

```
Inter-|   Receive                                                |  Transmit
 face |bytes    packets errs drop fifo frame compressed multicast|bytes ...
    lo:  1000    10    0 ...
  eth0: 500000  400    1 ...
```

- First two lines are headers, we skip them.
- Each remaining line is `iface: <16 numbers>`. The first 8 numbers are receive
  stats, the next 8 are transmit stats. Column 0 is receive bytes, column 8 is
  transmit bytes, and so on.
- We split on the `:` to get the interface name, then split the rest on
  whitespace to get the numbers, and pick the columns we care about by index.

### /proc/diskstats (disk I/O per device)

```
   8       0 sda 100 0 2000 50 200 0 4000 80 0 60 130
```

Fields by position (0 based, after splitting on whitespace):

| Index | Meaning |
| --- | --- |
| 0, 1 | major, minor device numbers |
| 2 | device name |
| 3 | reads completed |
| 5 | sectors read |
| 7 | writes completed |
| 9 | sectors written |
| 12 | time spent doing I/O, in milliseconds |

- **Gotcha: a "sector" here is always 512 bytes**, regardless of the drive's
  real physical or logical block size. This is a fixed kernel convention for
  this file. So bytes read equals sectors read times 512.
- We convert the I/O time from milliseconds to seconds (divide by 1000).
- We skip `loop0`, `ram0`, and similar pseudo devices with a small regex-like
  check, because they are noise.

### /proc/mounts plus statvfs (filesystem usage)

`/proc/mounts` lists mounted filesystems: `device mountpoint fstype options...`.
For each real filesystem we call the `statvfs("/mountpoint")` system call, which
fills a struct with block and inode counts:

| Field | Meaning |
| --- | --- |
| f_frsize | fundamental block size in bytes |
| f_blocks | total blocks (in f_frsize units) |
| f_bfree | free blocks |
| f_bavail | free blocks usable by non root users |
| f_files | total inodes |
| f_ffree | free inodes |

Total size in bytes is `f_blocks * f_frsize`. We skip pseudo filesystems
(tmpfs, cgroup, proc, and so on) using the `IGNORED_FSTYPE` set, and we skip a
mountpoint we have already seen.

Note: this is the one collector that reads real numbers via a syscall rather
than parsing text, and the one that can block if a mountpoint is a dead network
mount. See section 16 for why polling in a background thread helps here.

### /sys/class/thermal (temperature)

Each `thermal_zoneN` directory has a `temp` file (temperature in
**millidegrees Celsius**, so 45000 means 45.0 C) and a `type` file (a label
like `x86_pkg_temp`). We list the directory, read each zone, divide the temp by
1000, and attach the zone number and type as labels. This is our representative
of the /sys side of the project.

---

## 6. Code walkthrough part 1: the metric model

Now the code itself, `monitor.cpp`, top to bottom. This section covers the two
core data structures.

### File scope constants and linkage

```cpp
static const long USER_HZ = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
static const long SECTOR_SIZE = 512;
```

- `sysconf(_SC_CLK_TCK)` asks the C library for the clock tick rate at runtime.
  The ternary guards against a negative return (which means "unknown") by
  falling back to 100.
- `static` at file scope means **internal linkage**: the name is private to this
  translation unit (this .cpp file) and will not clash with a same named symbol
  elsewhere. For a single file program it is a habit, not a necessity, but it is
  the correct habit. Note that a namespace scope `const` already has internal
  linkage in C++ by default, so the `static` here is explicit and slightly
  redundant, which is fine.
- This is **dynamic initialization**: the value is computed when the program
  starts, not baked in at compile time, because it calls a function.

### Sample and Metric

```cpp
struct Sample {
    std::map<std::string, std::string> labels;  // map keeps labels sorted
    double value;
};

struct Metric {
    std::string name;
    std::string kind;   // "gauge" or "counter"
    std::string help;
    std::vector<Sample> samples{};

    Metric& add(double v, std::map<std::string, std::string> labels = {}) {
        samples.push_back({std::move(labels), v});
        return *this;
    }
};
```

Things to understand here:

- **A `Metric` is one "family":** a name plus its type and help, plus a list of
  samples. Each sample is a set of label values and a number. For example
  `node_cpu_seconds_total` is one Metric, and it has many samples, one per
  (cpu, mode) pair.
- **Why `std::map` for labels and not `unordered_map`.** `std::map` keeps keys
  sorted (it is a balanced binary tree). Sorted labels give us deterministic,
  stable output text, which makes the render function and the self test simple
  and repeatable. `unordered_map` would be faster but the order would be
  arbitrary. For a handful of labels, the speed difference is irrelevant, so
  correctness of ordering wins.
- **Aggregate type.** `Metric` has no user declared constructor, so it is an
  "aggregate". That is why we can write `Metric{"name", "counter", "help"}` and
  brace initialize the members in order. Having the member function `add` does
  not disqualify it; only a user declared constructor would.
- **`std::vector<Sample> samples{};` and why the `{}` matters.** When we write
  `Metric{"a","b","c"}` we only supply three of the four members. Without a
  default for `samples`, the compiler warns with
  `-Wmissing-field-initializers` ("did you forget a field?"). Giving `samples`
  a default member initializer of `{}` (an empty vector) tells the compiler
  "leaving this out is intentional", and the warning disappears. In C++14 and
  later a default member initializer does not stop the type from being an
  aggregate, so we keep brace initialization and lose the warning. This is a
  real thing that happened during the build, worth mentioning as attention to
  warnings.
- **`add` returns `Metric&` for chaining.** It lets us write
  `Metric{...}.add(value)` in one expression, used in the memory and load
  collectors. It returns a reference to the same object so the call can be
  chained or the result used directly.
- **`std::move(labels)`.** `labels` is a by value parameter, so it is already a
  private copy. Moving it into the vector transfers its internal storage instead
  of copying it again. This is a small efficiency habit: take the map by value
  (the caller may pass a temporary that gets moved in for free), then move it
  onward.

Interview point on the chaining plus temporary: in
`out.push_back(Metric{...}.add(value))`, a temporary Metric is created, `add`
mutates it and returns a reference to it, and `push_back` copies it into the
vector. The temporary lives until the end of the full statement, so this is
safe. Know why it is safe (temporary lifetime extends to the end of the full
expression).

---

## 7. Code walkthrough part 2: the registry and threads

### The Registry

```cpp
class Registry {
    std::mutex mu_;
    std::map<std::string, Metric> families_;
public:
    void set(const Metric& m) {
        std::lock_guard<std::mutex> lock(mu_);
        families_[m.name] = m;
    }
    std::vector<Metric> snapshot() {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<Metric> out;
        for (const auto& kv : families_) out.push_back(kv.second);
        return out;
    }
};
```

This is the shared state, and it is the single most important thing to explain
about the concurrency.

- **The problem.** Poller threads write while HTTP threads read. Concurrent
  access to a `std::map` from multiple threads, with at least one writer, is a
  **data race**, which is undefined behavior. We must synchronize.
- **The tool.** `std::mutex mu_` plus `std::lock_guard`. A `lock_guard` locks
  the mutex in its constructor and unlocks in its destructor. Because the
  destructor runs when the guard goes out of scope (including if an exception is
  thrown), you can never forget to unlock. This is **RAII**: tie a resource
  (the lock) to an object's lifetime.
- **`set` replaces the whole family.** `families_[m.name] = m` overwrites the
  entry for that name. We never mutate a family in place across threads. A
  poller builds a complete new `Metric` locally, then swaps it in under the
  lock in one step. This avoids two problems: a reader seeing a half updated
  family, and stale samples piling up (for example a network interface that
  disappeared, its samples are simply not in the new family).
- **`snapshot` copies out under the lock, then returns the copy.** The HTTP
  thread calls `snapshot()`, gets its own private vector of Metrics, and does
  all the slow work (building the text, writing to the socket) **without holding
  the lock**. Holding a lock only for the fast copy and never during I/O is the
  key to low contention. If two scrapes arrive at once, they each take the lock
  briefly to copy, then release it and render in parallel.

That last point is the interview gold: **keep critical sections short, never do
I/O while holding a lock.**

### Why a mutex and not something fancier

For this workload (a few writers on a timer, occasional readers) a plain mutex
is correct and simple. A reader writer lock (`std::shared_mutex`) would let
multiple readers in at once, but our readers only hold the lock for a quick copy
anyway, so it would add complexity for no real gain. Lock free structures would
be overkill. The lazy correct choice is one mutex.

---

## 8. Code walkthrough part 3: rendering and helpers

### Rendering to the Prometheus text format

```cpp
static std::string render(const std::vector<Metric>& families) {
    std::string out;
    for (const auto& m : families) {
        if (m.samples.empty()) continue;
        if (!m.help.empty()) out += "# HELP " + m.name + " " + escape_help(m.help) + "\n";
        out += "# TYPE " + m.name + " " + m.kind + "\n";
        for (const auto& s : m.samples)
            out += m.name + render_labels(s.labels) + " " + fmt_value(s.value) + "\n";
    }
    return out;
}
```

- Skip empty families (nothing to print). Print the HELP and TYPE lines, then
  one line per sample.
- The families come from `snapshot()`, which iterated a `std::map`, so they are
  already sorted by name. That is why the output is deterministic.

### Escaping

The format needs certain characters escaped so a value cannot break the syntax.

- `escape_label`: backslash becomes `\\`, double quote becomes `\"`, newline
  becomes `\n`. Those three, because label values live inside `"..."`.
- `escape_help`: only backslash and newline. HELP text is not quoted, so quotes
  do not need escaping there.

This is a small security and correctness point: never trust that a value is
clean, escape it. A device name or filesystem type could in theory contain a
quote.

### fmt_value

```cpp
static std::string fmt_value(double v) {
    if (v == static_cast<double>(static_cast<long long>(v)))
        return std::to_string(static_cast<long long>(v));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", v);
    return std::string(buf);
}
```

Everything is stored as `double`, but we do not want `16725774336` printed as
`1.67258e+10`, which is what the default float formatting would do and which is
ugly (though Prometheus would still parse it). So:

- If the double holds a whole number (the test `v == (double)(long long)v`), we
  print it as a plain integer with `std::to_string`.
- Otherwise (a fraction like 0.06) we use `snprintf` with `%g`, which gives a
  compact decimal like `0.06`.
- `snprintf` writes into a fixed `char buf[32]` and, unlike `sprintf`, will not
  overflow the buffer because we pass `sizeof(buf)`. A double never needs more
  than about 24 characters with `%g`, so 32 is safe.

### The parsing helpers

- **`read_file`** returns `std::optional<std::string>`. It opens the file, and
  if that fails returns `std::nullopt`. `std::optional` is the clean way to say
  "a string, or nothing". The caller checks `if (!text) return {};`. This is how
  every collector degrades gracefully when a file is missing. Reading is done
  with `ss << f.rdbuf()` which slurps the whole stream to end of file, which is
  required because /proc files report size 0.
- **`split_ws`** splits on any whitespace using a `std::istringstream` and
  `is >> tok`, which skips runs of spaces and tabs automatically. Perfect for
  these space aligned kernel files.
- **`split_lines`** splits on newlines with `std::getline`.
- **`trim`** removes leading and trailing whitespace using `find_first_not_of`
  and `find_last_not_of`. Used on /sys file contents, which have a trailing
  newline.
- **`sane`** replaces any character that is not a letter, digit, or underscore
  with `_`, to make a legal metric name. Note the cast:
  `std::isalnum(static_cast<unsigned char>(c))`. This is a real gotcha: the
  `<cctype>` functions have undefined behavior if you pass a `char` that is
  negative (which happens with bytes above 127 on platforms where `char` is
  signed). Casting to `unsigned char` first makes it safe. This is a classic
  interview trap about the ctype functions.
- **`to_double`** parses a string to a double and, importantly, checks the whole
  string was consumed:

  ```cpp
  char* end = nullptr;
  out = std::strtod(s.c_str(), &end);
  return end == s.c_str() + s.size();
  ```

  `strtod` sets `end` to the first character it could not parse. If `end` points
  at the null terminator (that is, at `c_str() + size()`), the entire token was
  a valid number. This rejects junk like `1/234` (it would stop at `/`). It is a
  stricter and exception free alternative to `std::stod`, which would throw on
  bad input and would silently accept trailing garbage.

- **`is_ignored_disk`** returns true for names like `loop0` or `ram3`: a known
  prefix followed by all digits. `d.compare(0, n, p) == 0` checks the first `n`
  characters equal the prefix `p`.
- **`IGNORED_FSTYPE`** is a `std::set<std::string>` of pseudo filesystem types
  to skip. `set::count(x)` returns 1 if present, 0 if not, so it reads as a
  membership test.

---

## 9. Code walkthrough part 4: the collectors

All collectors share one shape:

```cpp
static std::vector<Metric> collect_xxx(const std::string& procfs, const std::string& sysfs);
```

- They take the two roots so the caller can point them at `/proc` and `/sys` in
  production, or at `fixtures/proc` and `fixtures/sys` in the self test.
- **Unused parameter is left unnamed.** Most collectors use only one root. For
  example `collect_cpu(const std::string& procfs, const std::string&)` names the
  first and leaves the second nameless. An unnamed parameter still satisfies the
  common function signature (needed so they can all live in one array) but does
  not trigger the `-Wextra` "unused parameter" warning. Small detail, clean
  build.
- **They return by value** (`std::vector<Metric>`). Thanks to move semantics and
  copy elision, returning a vector by value does not copy the whole thing, it
  moves or elides. So this is both clean and cheap.

### collect_cpu, in detail

```cpp
for (const auto& line : split_lines(*text)) {
    auto f = split_ws(line);
    if (f.empty()) continue;
    const std::string& key = f[0];
    double v;
    if (key.rfind("cpu", 0) == 0 && key != "cpu") {
        std::string core = key.substr(3);
        for (int i = 0; i < 10; i++)
            if (static_cast<size_t>(i + 1) < f.size() && to_double(f[i + 1], v))
                cpu_sec.add(v / USER_HZ, {{"cpu", core}, {"mode", modes[i]}});
    } else if (key == "ctxt" && f.size() >= 2 && to_double(f[1], v)) ctxt.add(v);
    ...
}
```

- **`key.rfind("cpu", 0) == 0`** is the idiom for "does key start with cpu".
  `rfind(needle, 0)` only looks for the needle starting at position 0, so it
  returns 0 only if the string begins with it. In C++20 you would write
  `key.starts_with("cpu")`. Know both.
- **`key != "cpu"`** skips the aggregate line, keeping only `cpu0`, `cpu1`, and
  so on.
- **`f.size()` bounds checks before indexing.** We never touch `f[i+1]` without
  first checking it exists. Same for `f[1]` on the counter lines. This is how
  you avoid a crash on a short or malformed line.
- **`static_cast<size_t>(i + 1)`** avoids a signed and unsigned comparison
  warning: `i` is `int`, `f.size()` is `size_t` (unsigned). Comparing them
  directly warns, so we cast.
- The per core loop attaches two labels, `cpu` and `mode`, and divides by
  USER_HZ to convert ticks to seconds.

### collect_memory

Parses each line, strips the trailing `:` from the key, sanitizes it, and emits
bytes (value times 1024) if the unit is `kB`, else the raw value. Uses the
`Metric{...}.add(...)` chaining trick to build and push in one line.

### collect_netdev

Builds a small table of `{metric name, column index}` pairs, one map of Metrics
keyed by name, then for each interface line pulls the interface name (before the
`:`) and the numbers (after it) and stores the columns it wants. It requires at
least 16 columns so a truncated line is skipped.

### collect_diskstats

Splits each line, requires at least 13 fields, skips ignored devices, then reads
the fixed field positions. Bytes equal sectors times 512, I/O time is
milliseconds divided by 1000.

### collect_filesystem

The only collector using a syscall (`statvfs`) rather than parsing text. Reads
`/proc/mounts`, skips pseudo types and already seen mountpoints, calls
`statvfs`, and multiplies block counts by the block size to get bytes. Note the
`static_cast<double>(st.f_blocks) * st.f_frsize`: the fields are unsigned
integers, and we cast to double before multiplying so we do the math in the
same type we store, and to match Prometheus's float model.

### collect_thermal

The only collector on the /sys side. Uses POSIX directory reading:

```cpp
DIR* dir = opendir(base.c_str());
if (!dir) return {};
struct dirent* e;
while ((e = readdir(dir)) != nullptr) { ... }
closedir(dir);
```

`opendir`, `readdir`, `closedir` are the C directory API. We use them instead of
C++17 `std::filesystem` on purpose: `std::filesystem` sometimes needs an extra
link flag (`-lstdc++fs`) on older compilers, and the POSIX calls avoid that
portability wrinkle. We collect zone directory names, sort them for stable
output, then read the `temp` and `type` files inside each.

### The collector table and function pointers

```cpp
using CollectorFn = std::vector<Metric> (*)(const std::string&, const std::string&);
struct Collector { const char* name; CollectorFn fn; };
static const std::vector<Collector> COLLECTORS = { {"cpu", collect_cpu}, ... };
```

- **`CollectorFn` is a function pointer type.** `std::vector<Metric> (*)(...)`
  means "pointer to a function taking two `const std::string&` and returning a
  vector of Metric". Because every collector has the exact same signature, we
  can store them all in one list and loop over them. This is why the unused
  parameter had to stay in the signature.
- `COLLECTORS` is that list, each entry pairing a human name (for logs) with the
  function pointer. `main` loops over it to start one poller per collector, and
  the self test loops over it to run them all.

This is a lightweight version of the "strategy" idea: a uniform interface (the
function signature) with interchangeable implementations (each collector),
selected from a table. No inheritance or virtual functions needed, a function
pointer is enough.

---

## 10. Code walkthrough part 5: the HTTP server and sockets

This is the part most C++ programmers have seen the least, so go slow.

### The socket lifecycle

A TCP server follows a fixed sequence of system calls:

```
socket()  -> create an endpoint, get a file descriptor
bind()    -> attach it to an address and port
listen()  -> mark it as accepting connections
accept()  -> block until a client connects, return a new fd for that client
recv()/send() on the client fd
close()   -> done with the client fd
```

A **file descriptor** (fd) is just a small integer the kernel hands you to refer
to an open thing (a file, a socket, a pipe). Sockets are fds too, which is why
we `close(fd)` them like files.

### run_server, line by line

```cpp
int srv = socket(AF_INET, SOCK_STREAM, 0);
```
Create an IPv4 (`AF_INET`), TCP (`SOCK_STREAM`) socket. Returns an fd, or a
negative number on error.

```cpp
int one = 1;
setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
```
`SO_REUSEADDR` lets us bind the port again immediately after a restart. Without
it, the port can sit in the `TIME_WAIT` state for a minute or two and `bind`
would fail with "address already in use". This is the option everyone forgets
and then wonders why they cannot restart their server.

```cpp
sockaddr_in addr{};
addr.sin_family = AF_INET;
addr.sin_port = htons(static_cast<uint16_t>(port));
if (host.empty() || host == "0.0.0.0") addr.sin_addr.s_addr = INADDR_ANY;
else inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
```
- `sockaddr_in{}` value initializes the struct to all zeros.
- `htons` means "host to network short". Network byte order is big endian.
  Your x86 machine is little endian. Ports and addresses go on the wire in
  network order, so we must convert. Forgetting `htons` is a classic bug that
  makes you bind the wrong port (for 9101 you would bind 39461).
- `INADDR_ANY` (which is 0) means "listen on all network interfaces". If a
  specific host was given, `inet_pton` ("presentation to network") parses the
  dotted string like `127.0.0.1` into the binary address.

```cpp
if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { ... }
```
`bind` attaches the socket to the address. **Why the `reinterpret_cast`:** the
sockets API predates any notion of subtyping and takes a generic
`struct sockaddr*`, but there are family specific structs like `sockaddr_in`
(IPv4) and `sockaddr_in6` (IPv6) that you actually fill in. The convention is to
fill the specific one and cast its pointer to the generic type. It is ugly but
it is how the API works everywhere.

```cpp
listen(srv, 16);
```
Start accepting. `16` is the backlog: how many not yet accepted connections the
kernel will queue. Plenty for a scrape target.

```cpp
while (!stop->load()) {
    int fd = accept(srv, nullptr, nullptr);
    if (fd < 0) {
        if (stop->load()) break;
        continue;
    }
    std::thread(handle_client, fd, reg).detach();
}
```
- `accept` blocks until a client connects, then returns a fresh fd for that one
  client. The two `nullptr`s say we do not care to learn the client's address.
- If `accept` returns negative, it was either interrupted by our shutdown signal
  (in which case `stop` is now true and we break) or a transient error (we
  continue and try again).
- **`std::thread(handle_client, fd, reg).detach()`** spawns a new thread that
  runs `handle_client(fd, reg)`, then detaches it. Detach means "I will not
  join this thread, let it clean itself up when it finishes". This is the
  "thread per connection" model. It is fine here because scrapes are infrequent
  and short. Under heavy load you would use a thread pool instead (see section
  17).

### handle_client

```cpp
char buf[4096];
ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
if (n <= 0) { close(fd); return; }
buf[n] = '\0';
std::string method, path;
std::istringstream(std::string(buf)) >> method >> path;
```
- `recv` reads up to 4095 bytes into the buffer. `n` is how many it actually
  read, or 0 (peer closed) or negative (error).
- **`ssize_t`** is the signed version of `size_t`, used for "count or negative
  error" returns.
- We null terminate at `buf[n]` so it is a valid C string, then extract the
  first two whitespace separated tokens. For `GET /metrics HTTP/1.1` that gives
  `method = "GET"`, `path = "/metrics"`.
- **The simplification:** we do exactly one `recv`. TCP is a byte stream, so in
  theory a request could arrive split across several reads. In practice a
  Prometheus or browser GET request fits in a single small packet, and this is a
  scrape target on a trusted network, not a public web server, so one read is
  enough. We note this as a known corner cut. A hardened version would loop
  until it has the full request headers.

Then we route on `path`, build the body and content type, and format a minimal
HTTP response:

```cpp
resp = "HTTP/1.0 200 OK\r\nContent-Type: " + ctype +
       "\r\nContent-Length: " + std::to_string(body.size()) +
       "\r\nConnection: close\r\n\r\n" + body;
```
- HTTP headers end each line with `\r\n` (carriage return, line feed), and a
  blank line (`\r\n\r\n`) separates headers from the body. This is the actual
  HTTP wire format, we are writing it by hand.
- `Content-Length` tells the client how many body bytes to expect.
- `Connection: close` and `HTTP/1.0` mean we do not keep the connection alive,
  we close after one response. Simple and correct for scraping.
- Unknown paths get a `404 Not Found`.

### send_all

```cpp
size_t sent = 0;
while (sent < s.size()) {
    ssize_t n = send(fd, s.data() + sent, s.size() - sent, 0);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
}
```
**Why a loop:** `send` is allowed to send fewer bytes than you asked (a "short
write"), especially for a large body. You must call it again for the rest. This
loop keeps sending from where it left off until the whole string is out or an
error occurs. Beginners write a single `send` and get truncated responses under
load. Looping until done is the correct pattern.

---

## 11. Code walkthrough part 6: signals and shutdown

```cpp
static std::atomic<bool>* g_stop = nullptr;
static void on_signal(int) { if (g_stop) g_stop->store(true); }
```

And in `main`:

```cpp
std::signal(SIGPIPE, SIG_IGN);
struct sigaction sa{};
sa.sa_handler = on_signal;
sigemptyset(&sa.sa_mask);
sigaction(SIGINT, &sa, nullptr);
sigaction(SIGTERM, &sa, nullptr);
```

A **signal** is an asynchronous notification from the OS. `SIGINT` is Ctrl+C.
`SIGTERM` is the polite "please stop" that `systemctl stop` or `kill` sends.

- **The shutdown mechanism.** When one of these arrives, `on_signal` sets the
  shared `stop` flag to true. The server loop and every poller loop check that
  flag and exit cleanly. `g_stop` is a global pointer to the flag because a
  signal handler takes only an `int` and cannot be handed the local `stop`
  variable any other way.
- **Why `std::atomic<bool>`.** The flag is written by the signal handler and
  read by the threads, concurrently. A plain `bool` would be a data race. An
  atomic makes the read and write well defined and visible across threads. Also,
  writing a lock free atomic is one of the very few operations that is safe to do
  inside a signal handler. Calling something like `printf` in a handler would
  not be safe, and we are careful not to.
- **Why no `SA_RESTART`.** By default some systems automatically restart a
  system call like `accept` if a signal interrupts it. We deliberately leave
  `sa_flags` at 0 (no `SA_RESTART`), so when the signal fires, `accept` returns
  with `errno == EINTR` instead of restarting. That is what lets the server loop
  notice `stop` and break out. If we had `SA_RESTART`, `accept` would just keep
  blocking and we could never exit the loop. This is a subtle and very
  interviewable detail.
- **Why ignore `SIGPIPE`.** If we write to a socket whose client already hung
  up, the OS sends us `SIGPIPE`, whose default action is to kill the process. We
  set it to `SIG_IGN` (ignore), so instead `send` just returns an error, which
  `send_all` handles by breaking. One rude client should never take down the
  exporter.

Then `main` sets `stop`, and joins every poller thread so they finish their
current iteration and exit before the program returns. The pollers sleep in 100
millisecond steps rather than one long sleep, so after `stop` is set they wake
up quickly and the join does not hang for a full interval.

---

## 12. Code walkthrough part 7: the self test

```cpp
#define CHECK(cond) do { if (!(cond)) { \
    std::fprintf(stderr, "selftest FAIL: %s (line %d)\n", #cond, __LINE__); g_fail = 1; } } while (0)
```

- This is our tiny test assertion. If the condition is false, it prints the
  failing condition and the line number and sets a failure flag.
- **`#cond`** is the preprocessor "stringize" operator: it turns the code of the
  condition into a string literal, so the message shows exactly what failed.
- **`__LINE__`** expands to the current line number.
- **The `do { ... } while (0)` wrapper** is the standard way to write a
  multi statement macro. It makes the macro behave like a single statement, so
  it works correctly even when used as the body of an `if` without braces, and
  it forces a semicolon after the call. Without it, an `if (x) CHECK(...); else`
  would break.

The test itself runs every collector against the `fixtures/` sample files,
flattens all samples into a map keyed by "name plus rendered labels", and checks
known values:

```cpp
auto val = [&](const std::string& k) -> double {
    auto it = m.find(k);
    return it == m.end() ? NAN : it->second;
};
auto approx = [](double a, double b) { return std::fabs(a - b) < 1e-6; };
```

- **Lambdas.** `val` is a lambda capturing `m` by reference (`[&]`) that looks
  up a key and returns its value, or `NAN` (not a number) if the key is missing.
  `approx` is a lambda with no captures (`[]`) that compares two doubles with a
  tolerance.
- **Why compare doubles with a tolerance.** Floating point math is not exact, so
  `==` on doubles is unreliable. `fabs(a - b) < 1e-6` asks "are they close
  enough". Standard practice.
- **The NAN trick.** If a key is missing, `val` returns NAN, and any comparison
  with NAN is false, so `approx(NAN, x)` is false and the CHECK fails. This means
  a missing metric fails the test just like a wrong value, with no extra code.

It also checks the negative cases: that a nonexistent root yields an empty
result (graceful degradation), that `loop0` is filtered out, and that the
renderer escapes quotes and newlines and prints a whole number cleanly.

`run_selftest` returns `g_fail` (0 for pass), and `main` returns that as the
process exit code. Exit code 0 means success by Unix convention, so
`make test` passing or failing is visible to any CI system.

---

## 13. Code walkthrough part 8: main and wiring

```cpp
for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--listen" && i + 1 < argc) listen = argv[++i];
    else if (a == "--interval" && i + 1 < argc) interval = std::atof(argv[++i]);
    ...
    else { std::fprintf(stderr, "unknown arg: %s\n", a.c_str()); return 2; }
}
```

- Plain hand rolled argument parsing. `argv[++i]` consumes the next token as the
  flag's value and advances the index so the loop skips it.
- An unknown flag prints an error and returns 2. Returning a nonzero code on bad
  input is correct CLI behavior.

```cpp
auto pos = listen.rfind(':');
std::string host = pos == std::string::npos ? "" : listen.substr(0, pos);
int port = std::atoi((pos == std::string::npos ? listen : listen.substr(pos + 1)).c_str());
```

- Splits `host:port`. `rfind(':')` finds the last colon. For `:9101` the host is
  empty (bind all interfaces) and the port is 9101. This only handles IPv4 style
  addresses; an IPv6 literal has many colons and would need bracket parsing, a
  noted limitation.

```cpp
Registry reg;
std::atomic<bool> stop{false};
g_stop = &stop;
...
std::vector<std::thread> pollers;
for (const auto& c : COLLECTORS)
    pollers.emplace_back(poller_loop, c.fn, &reg, procfs, sysfs, interval, &stop, c.name);
...
int rc = run_server(host, port, &reg, &stop);
stop.store(true);
for (auto& t : pollers) t.join();
```

- **`emplace_back(poller_loop, ...)`** constructs a `std::thread` directly inside
  the vector, passing `poller_loop` and its arguments. A `std::thread` is
  move only (you cannot copy a running thread), and `emplace_back` builds it in
  place, which is exactly what we need.
- **Why we pass `&reg` and `&stop` (pointers), not references.** `std::thread`
  copies each argument into its own internal storage before the new thread runs.
  If you pass a reference directly, it gets copied by value (a decay copy), which
  is not what you want for shared state. To truly share, you pass a pointer (as
  we do) or wrap the reference in `std::ref`. Passing pointers makes the sharing
  explicit and is a common, safe choice. This is a very common threading
  interview question.
- After `run_server` returns (because a signal set `stop`), we set `stop` again
  for good measure and `join` every poller. **`join` blocks until that thread
  has finished**, guaranteeing a clean shutdown with no thread still touching
  `reg` as the program tears down. The alternative, letting them be killed
  abruptly at process exit, risks a thread mid write. Joining is the correct,
  tidy shutdown.

---

## 14. The concurrency model in depth

Be ready to draw this and reason about safety.

**Shared state:** exactly one object is shared across threads, the `Registry`.
Everything else is thread local (each poller has its own locals, each handler
its own buffer and snapshot).

**Who touches it:**
- N poller threads call `reg.set(...)` (write).
- M handler threads call `reg.snapshot()` (read).
- Both `set` and `snapshot` take the same mutex, so at most one is inside the
  registry at a time. No data race.

**The stop flag** is the other piece of shared state, an `std::atomic<bool>`.
Atomics do not need a mutex, they are safe to read and write concurrently by
design. It is read by all threads and written by the signal handler and main.

**Why this is race free, stated precisely:** a data race in C++ is two threads
accessing the same memory, at least one writing, with no synchronization. Our
map is only ever accessed while holding `mu_`, which provides that
synchronization (a happens before relationship between an unlock and the next
lock). The flag is atomic, which is synchronized by definition. There is no
other shared mutable memory. Therefore no data race, therefore no undefined
behavior from concurrency.

**Why the design scales for its use case:** the lock is held only for a fast
map copy, never during file reads (pollers read into locals first) or during
network writes (handlers render and send after releasing the lock, working on
their private snapshot). So the critical sections are tiny and contention is
near zero even if several scrapes overlap.

**Staleness tradeoff:** because pollers refresh on an interval, a scrape can see
data up to one interval old. For host metrics on a 5 second poll and a 15 second
scrape, that is fine. If you needed always fresh values you would collect on
scrape instead (section 16).

---

## 15. Error handling philosophy

The rule in this codebase: **fail soft at the edges, never crash, never report a
wrong number.**

- **Missing file:** `read_file` returns `std::nullopt`, the collector returns an
  empty vector, and that metric is simply absent from the output. A wrong kernel
  or an unmounted /sys does not crash the program, it just omits data.
- **Malformed line:** every field access is bounds checked (`f.size() >= 2`
  before `f[1]`), and every number is validated by `to_double` (which rejects
  partial parses). A garbage line is skipped, not guessed at.
- **A collector that somehow throws:** the poller wraps the call in
  `try { ... } catch (const std::exception& e)`, logs it, and tries again next
  tick. One bad read does not kill the poller thread, let alone the process.
- **A rude HTTP client:** short reads and short writes are handled, and
  `SIGPIPE` is ignored so a client that disconnects mid response cannot kill us.
- **A dead mountpoint:** `statvfs` failing returns nonzero and we skip that
  mount rather than blocking forever on it (and because it runs in a poller
  thread, even a slow statvfs does not stall scrapes).

The theme for an interview: at every boundary (file, parse, syscall, network,
signal) there is a defined, safe behavior. The failure mode is "less data",
never "crash" or "lie".

---

## 16. Design decisions and tradeoffs

This section is where interviews are won. For each choice, know the alternative
and why you picked what you picked.

### Background pollers vs collect on scrape

- **What we did:** background threads poll on a timer and cache results in the
  registry, the scrape just reads the cache.
- **The alternative:** read /proc only when a scrape arrives (this is what the
  real node_exporter does).
- **Tradeoffs.** Polling decouples scrape latency from read latency, so a scrape
  is always fast and a slow read (a stuck NFS mount in the filesystem collector)
  cannot stall the scrape. The cost is that data can be up to one interval stale,
  and we do work even when nobody is scraping. Collect on scrape is always fresh
  and does zero idle work, but a slow read slows or piles up scrapes.
- **Why polling here:** the project brief explicitly asked for "multi threaded
  pollers", and polling is the model that best isolates scrape latency from a
  misbehaving source. It also directly demonstrates the threading and
  synchronization skills the project is meant to show.

### C++ vs Go vs Python

- **Go** is the usual language for Prometheus exporters (node_exporter is Go). It
  has built in concurrency and a garbage collector, so it is faster to write.
- **Python** is the simplest to write but needs an interpreter installed and its
  threads share one lock (the GIL), which limits CPU bound parallelism, though it
  is fine for this I/O bound work.
- **C++** gives a single small native binary, no runtime or interpreter, direct
  system calls, and tight control over memory and threads. For a systems tool
  that reads kernel files and runs as a long lived daemon, that is a natural fit,
  and it is the stated stack for this project.

### Raw sockets vs an HTTP library

- **What we did:** hand write a minimal HTTP/1.0 server on POSIX sockets.
- **The alternative:** pull in a header only library like cpp-httplib.
- **Tradeoff.** We serve exactly one real endpoint to a trusted scraper, so a
  full HTTP stack (keep alive, chunked encoding, TLS, robust parsing) is more
  than we need, and adding a dependency works against the "no dependencies, drop
  it on any box" goal. The cost is that our parser is deliberately minimal (one
  read, no keep alive). For a public facing server you would use a real library.

### Everything is a double

- Prometheus stores every sample as a 64 bit float on its own. So representing
  values as `double` in our code loses no precision that would survive the wire
  anyway, and it lets one parse path (`to_double`) handle every field, integer
  or fractional. The only care needed is printing whole numbers without
  scientific notation, which `fmt_value` handles.

### node_exporter compatible names

- By matching the exact metric names node_exporter uses, existing Grafana
  dashboards and Prometheus alert rules work against this exporter unchanged.
  That is the entire value of "drop-in scrape target". It costs nothing and buys
  instant compatibility.

### Single file, static functions

- One translation unit means the simplest possible build (`c++ ... monitor.cpp`),
  no headers to keep in sync, no link step across objects. `static` on every
  free function keeps them file private. For a program this size, one file is
  the lazy correct choice, and the self test lives in the same binary behind a
  `--selftest` flag so there is no separate test build either.

---

## 17. Limitations and how I would harden it

Knowing your own program's weak spots signals seniority. Volunteer these.

- **HTTP parsing is one read.** Fine for a scrape target, but it would mishandle
  a request split across packets or a pipelined request. Fix: loop `recv` until
  the header terminator `\r\n\r\n` is seen, or use a real HTTP library.
- **Thread per scrape.** Fine at scrape frequencies (one request every several
  seconds). Under a flood it would create many threads. Fix: a small fixed
  thread pool, or an event loop with `epoll`.
- **No TLS or authentication.** Anyone who can reach the port can read the
  metrics. Fix: run behind a reverse proxy that adds TLS and auth, or add TLS
  directly. Metrics can leak information, so on an untrusted network this
  matters.
- **IPv4 only in the listen parser.** An IPv6 literal has multiple colons and
  would confuse the `host:port` split. Fix: parse `[::1]:9101` bracket form.
- **Only counters and gauges.** No histograms or summaries. Fine for host
  metrics, which are all instantaneous values or monotonic counters.
- **Mount path escaping.** `/proc/mounts` encodes spaces in paths as `\040`. We
  do not decode that. Fix: unescape octal sequences in the mountpoint label.
- **Per poll work when idle.** We poll even if nothing scrapes. For host metrics
  the cost is trivial, but a collect on scrape hybrid would avoid it.
- **`statvfs` on a hung mount** can still block the filesystem poller thread
  (not the scrape, thanks to the polling design, but that one thread). Fix: run
  the syscall with a timeout or in a throwaway thread.

---

## 18. C++ concepts cheat sheet

Quick revision of the language features this project leans on. If any of these
is fuzzy, drill it, because the interviewer will poke at whichever you used.

- **RAII (Resource Acquisition Is Initialization).** Tie a resource to an
  object's lifetime so cleanup is automatic. `std::lock_guard` unlocks the mutex
  in its destructor, `std::ifstream` closes the file in its destructor. You never
  write manual unlock or close, and it is exception safe. This is the single most
  important C++ idiom.
- **References vs pointers.** A reference is an alias, cannot be null, cannot be
  reseated. A pointer can be null and can point elsewhere. We take function
  arguments as `const std::string&` to avoid copying, and we pass `&reg` as a
  pointer to threads because thread arguments are copied and we want shared
  access to the one real object.
- **`const` correctness.** `const std::string&` promises we will not modify the
  argument, which lets callers pass temporaries and makes intent clear. `const
  auto&` in a range for loop iterates without copying and without allowing
  mutation.
- **Move semantics.** Moving transfers a resource (like a vector's heap buffer)
  instead of copying it. `std::move(labels)` casts to an rvalue so the vector's
  `push_back` moves the map in. Returning a `std::vector` by value moves or is
  elided, not copied.
- **Copy elision and RVO.** The compiler is allowed to construct a returned
  object directly in the caller, skipping the copy or move entirely. That is why
  returning big objects by value is cheap here.
- **`std::optional<T>`.** Holds a `T` or nothing. Cleaner and safer than
  returning a sentinel value or an out parameter plus a bool. We use it for
  "read the file, or not".
- **Aggregates and aggregate initialization.** A simple struct with no user
  declared constructor can be brace initialized member by member:
  `Metric{"a","b","c"}`. Default member initializers (like `samples{}`) are
  allowed and silence missing field warnings.
- **`std::map` vs `std::unordered_map`.** map is an ordered tree (sorted keys,
  O(log n)), unordered_map is a hash table (arbitrary order, average O(1)). We
  chose map for deterministic sorted output.
- **`std::mutex` and `std::atomic`.** A mutex gives mutual exclusion for a block
  of code (a critical section). An atomic makes a single variable's reads and
  writes indivisible and visible across threads without a lock. Use a mutex to
  protect a compound structure like the map, use an atomic for a single flag.
- **`std::thread`.** Move only. `join()` waits for it, `detach()` lets it run on
  its own. You must do one or the other before the `thread` object is destroyed,
  or the program calls `terminate`.
- **Function pointers.** `ReturnType (*)(Args...)`. A way to store and pass
  functions with a common signature, used for the collector table without any
  inheritance.
- **Lambdas.** Inline anonymous functions. `[&]` captures surrounding variables
  by reference, `[]` captures nothing. Used for the little helpers in the self
  test.
- **`static` at file scope.** Internal linkage, the name is private to this .cpp
  file.
- **Undefined behavior we specifically avoided.** Passing a possibly negative
  `char` to `std::isalnum` (fixed with a cast to `unsigned char`), indexing a
  vector out of bounds (fixed with size checks), and a data race on the map
  (fixed with the mutex).
- **`reinterpret_cast`.** A blunt "treat these bits as that type" cast. We use it
  only where the sockets API forces it (`sockaddr_in*` to `sockaddr*`), which is
  the sanctioned use. Prefer `static_cast` everywhere else, as we do for the
  numeric conversions.

---

## 19. Likely interview questions with answers

Short, sharp answers you can say out loud.

**Q: Walk me through what happens on one scrape.**
Prometheus opens a TCP connection and sends `GET /metrics`. `accept` returns a
new fd, we spawn a handler thread. It reads the request, calls
`registry.snapshot()` which copies the current metrics under a brief lock, then
releases the lock and renders that copy to the Prometheus text format, writes an
HTTP/1.0 response with the right content type and content length, and closes the
connection.

**Q: What happens on one poll?**
A poller thread wakes on its interval, calls its collector, which reads its
/proc or /sys file, parses the text into `Metric` objects, and returns them. The
poller stores each one in the registry with `set`, which takes the lock and
replaces that metric family wholesale. Then it sleeps the interval in small
steps and repeats.

**Q: How do you avoid data races?**
Only one object is shared, the registry, and it is guarded by a mutex, so reads
and writes never overlap. The one other shared value, the shutdown flag, is a
`std::atomic<bool>`. Everything else is thread local. So there is no unsynchronized
shared mutable state.

**Q: Why hold the lock so briefly?**
Because holding a lock during slow work (file reads, building strings, network
writes) serializes everything and kills throughput. We copy the map under the
lock, then do all the slow rendering and sending outside it, on a private copy.

**Q: Counter or gauge, and why does it matter?**
A counter only increases and is used with `rate()`; a gauge moves both ways.
CPU seconds and bytes transferred are counters, memory free and temperature are
gauges. It matters because Prometheus's rate math assumes counter semantics and
handles counter resets on reboot; mislabeling breaks the math.

**Q: Why divide CPU by USER_HZ and disk by 512?**
The kernel reports CPU time in clock ticks (USER_HZ per second, read via
sysconf) and disk data in fixed 512 byte sectors. Prometheus wants base units,
seconds and bytes, so we convert.

**Q: What is /proc?**
A virtual filesystem the kernel generates on read, exposing kernel and process
state as text. The files are not on disk and report size 0, so you read to EOF.

**Q: Why no SA_RESTART on your signal handler?**
So that a shutdown signal interrupts the blocking `accept` (it returns EINTR)
instead of transparently restarting it. That is how the server loop notices the
stop flag and exits. With SA_RESTART it would block forever.

**Q: Why ignore SIGPIPE?**
Writing to a socket a client already closed raises SIGPIPE, which by default
kills the process. Ignoring it turns that into a normal `send` error we handle,
so one client disconnecting cannot crash the exporter.

**Q: Why pass pointers to your threads instead of references?**
`std::thread` copies its arguments into the new thread's storage. A reference
would be decay copied, defeating the point. Passing a pointer (or `std::ref`)
shares the one real object, which is what we want for the registry and the stop
flag.

**Q: Why is returning a big vector by value not slow?**
Move semantics and copy elision. The compiler either constructs it directly in
the caller or moves the internal buffer, so there is no deep copy.

**Q: What breaks under load and how would you fix it?**
Thread per connection would spawn too many threads under a flood, and the one
read HTTP parser is minimal. I would add a thread pool or an epoll event loop
and a proper request reader. For a scrape target polled every few seconds,
neither is a problem in practice.

**Q: How do you test something that reads Linux only files on a Mac?**
The collectors take the /proc and /sys roots as parameters, so the self test
points them at checked in `fixtures/` files and asserts on the parsed numbers.
No Linux and no network needed, so it runs in CI anywhere.

**Q: Where could a wrong number sneak in, and how do you prevent it?**
At parsing. A partially numeric token or a short line could produce a wrong
value. `to_double` rejects any token that is not fully a number, and every field
access is bounds checked, so a bad line is skipped rather than misread.

---

## 20. Build, run, test, deploy

```bash
make                 # builds ./monitor with -std=c++17 -O2 -Wall -Wextra -pthread
./monitor --selftest # runs the built in tests against fixtures/
./monitor            # serves on :9101, reads real /proc and /sys on Linux
curl -s localhost:9101/metrics
```

- **`-pthread`** is both a compile and a link flag. It turns on thread safe
  library behavior and links the pthread library that `std::thread` sits on.
- **`-Wall -Wextra`** turn on the common warnings. We keep the build warning
  free, which is why the `samples{}` default and the unnamed parameters exist.
- **`-O2`** is standard optimization.

On a non Linux machine you can still exercise everything by pointing the roots
at the fixtures:

```bash
./monitor --procfs fixtures/proc --sysfs fixtures/sys --listen :9101
```

Deploy on Linux is a systemd unit (`deploy/linux-system-monitor.service`) that
runs the binary as an unprivileged dynamic user. Reading /proc and /sys needs no
special privileges.

---

## 21. Glossary

- **Exporter.** A program that exposes some system's state as Prometheus
  metrics. This project is one.
- **Scrape.** A single HTTP GET the Prometheus server makes to a target to pull
  its current metrics.
- **Target.** An endpoint Prometheus scrapes. Our `host:9101/metrics`.
- **Exposition format.** The plain text metric format we emit.
- **Counter / Gauge.** Metric types: only up vs up and down.
- **Label.** A key value pair that dimensions a metric, like `cpu="0"`.
- **procfs / sysfs.** Virtual filesystems at /proc and /sys that expose kernel
  state as files.
- **USER_HZ.** Clock ticks per second (usually 100), the unit of CPU time in
  /proc/stat.
- **Sector.** A fixed 512 byte unit used by /proc/diskstats.
- **File descriptor (fd).** A small integer the kernel gives you to refer to an
  open file, socket, or pipe.
- **Socket.** An endpoint for network communication, used through fds.
- **Network byte order.** Big endian, the order multi byte values go on the
  wire; `htons` converts a port to it.
- **Backlog.** The queue length for pending connections, the second argument to
  `listen`.
- **RAII.** Resource Acquisition Is Initialization: cleanup tied to object
  lifetime.
- **Mutex.** A lock giving one thread at a time access to a critical section.
- **Atomic.** A variable whose reads and writes are indivisible and thread safe
  without a lock.
- **Data race.** Concurrent access to the same memory with at least one writer
  and no synchronization. Undefined behavior. We avoid it with the mutex and the
  atomic.
- **Signal.** An asynchronous OS notification, like SIGINT (Ctrl+C) or SIGTERM.
- **EINTR.** The error a blocking system call returns when a signal interrupts
  it.
- **RVO / copy elision.** The compiler skipping a copy or move when returning by
  value.
```
