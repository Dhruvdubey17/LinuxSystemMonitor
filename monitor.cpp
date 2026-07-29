// Linux System Monitor: a Prometheus exporter that reads host telemetry
// straight from /proc and /sys. One poller thread per subsystem writes into a
// shared registry; an HTTP endpoint renders whatever is in the registry, so a
// scrape never waits on a file read.
//
// Build:  make            (or: c++ -std=c++17 -O2 -pthread -o monitor monitor.cpp)
// Run:    ./monitor --listen :9101
// Test:   ./monitor --selftest      (parses the fixtures/ sample files)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <unistd.h>

// Kernel reports CPU time in USER_HZ ticks and disk stats in 512-byte sectors.
static const long USER_HZ = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
static const long SECTOR_SIZE = 512;

// ---------------------------------------------------------------- metrics

struct Sample {
    std::map<std::string, std::string> labels;  // map keeps labels sorted
    double value;
};

struct Metric {
    std::string name;
    std::string kind;   // "gauge" or "counter"
    std::string help;
    std::vector<Sample> samples{};   // default so a 3-field brace init stays warning-free

    Metric& add(double v, std::map<std::string, std::string> labels = {}) {
        samples.push_back({std::move(labels), v});
        return *this;
    }
};

// Latest metric family per name. Read by the HTTP endpoint, written by pollers.
class Registry {
    std::mutex mu_;
    std::map<std::string, Metric> families_;   // map keeps families sorted
public:
    void set(const Metric& m) {
        std::lock_guard<std::mutex> lock(mu_);
        families_[m.name] = m;   // swap the whole family, no half-updated state
    }
    std::vector<Metric> snapshot() {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<Metric> out;
        for (const auto& kv : families_) out.push_back(kv.second);
        return out;
    }
};

static std::string escape_label(std::string v) {
    std::string out;
    for (char c : v) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

static std::string escape_help(std::string v) {
    std::string out;
    for (char c : v) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

static std::string fmt_value(double v) {
    // Print integers without a decimal so byte counts stay readable.
    if (v == static_cast<double>(static_cast<long long>(v)))
        return std::to_string(static_cast<long long>(v));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", v);
    return std::string(buf);
}

static std::string render_labels(const std::map<std::string, std::string>& labels) {
    if (labels.empty()) return "";
    std::string out = "{";
    bool first = true;
    for (const auto& kv : labels) {
        if (!first) out += ",";
        out += kv.first + "=\"" + escape_label(kv.second) + "\"";
        first = false;
    }
    out += "}";
    return out;
}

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

// ---------------------------------------------------------------- helpers

static std::optional<std::string> read_file(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return std::nullopt;
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream is(s);
    std::string tok;
    while (is >> tok) out.push_back(tok);
    return out;
}

static std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream is(s);
    std::string line;
    while (std::getline(is, line)) out.push_back(line);
    return out;
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Metric names must be [a-zA-Z0-9_]; meminfo has keys like "Active(anon)".
static std::string sane(std::string s) {
    for (char& c : s)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') c = '_';
    return s;
}

static bool to_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return end == s.c_str() + s.size();
}

static bool is_ignored_disk(const std::string& d) {
    for (const char* p : {"loop", "ram"}) {
        size_t n = std::strlen(p);
        if (d.size() > n && d.compare(0, n, p) == 0) {
            bool all_digits = true;
            for (size_t i = n; i < d.size(); i++)
                if (!std::isdigit(static_cast<unsigned char>(d[i]))) { all_digits = false; break; }
            if (all_digits) return true;
        }
    }
    return false;
}

static const std::set<std::string> IGNORED_FSTYPE = {
    "proc", "sysfs", "tmpfs", "devtmpfs", "devpts", "cgroup", "cgroup2",
    "mqueue", "overlay", "squashfs", "debugfs", "tracefs", "securityfs",
    "pstore", "autofs", "hugetlbfs", "fusectl", "configfs", "bpf", "ramfs",
};

// ---------------------------------------------------------------- collectors
// Each takes the procfs and sysfs roots and returns metric families. A missing
// source yields nothing instead of crashing, so a wrong kernel or absent mount
// just omits that data. Unused root is left unnamed to keep the build clean.

static std::vector<Metric> collect_cpu(const std::string& procfs, const std::string&) {
    auto text = read_file(procfs + "/stat");
    if (!text) return {};
    Metric cpu_sec{"node_cpu_seconds_total", "counter", "Seconds each CPU spent in each mode."};
    Metric ctxt{"node_context_switches_total", "counter", "Context switches since boot."};
    Metric boot{"node_boot_time_seconds", "gauge", "Unix time of last boot."};
    Metric forks{"node_forks_total", "counter", "Forks since boot."};
    Metric running{"node_procs_running", "gauge", "Processes in runnable state."};
    Metric blocked{"node_procs_blocked", "gauge", "Processes blocked on I/O."};
    static const char* modes[] = {"user", "nice", "system", "idle", "iowait",
                                   "irq", "softirq", "steal", "guest", "guest_nice"};
    for (const auto& line : split_lines(*text)) {
        auto f = split_ws(line);
        if (f.empty()) continue;
        const std::string& key = f[0];
        double v;
        if (key.rfind("cpu", 0) == 0 && key != "cpu") {   // per-core lines only, skip aggregate
            std::string core = key.substr(3);
            for (int i = 0; i < 10; i++)
                if (static_cast<size_t>(i + 1) < f.size() && to_double(f[i + 1], v))
                    cpu_sec.add(v / USER_HZ, {{"cpu", core}, {"mode", modes[i]}});
        } else if (key == "ctxt" && f.size() >= 2 && to_double(f[1], v)) ctxt.add(v);
        else if (key == "btime" && f.size() >= 2 && to_double(f[1], v)) boot.add(v);
        else if (key == "processes" && f.size() >= 2 && to_double(f[1], v)) forks.add(v);
        else if (key == "procs_running" && f.size() >= 2 && to_double(f[1], v)) running.add(v);
        else if (key == "procs_blocked" && f.size() >= 2 && to_double(f[1], v)) blocked.add(v);
    }
    return {cpu_sec, ctxt, boot, forks, running, blocked};
}

static std::vector<Metric> collect_memory(const std::string& procfs, const std::string&) {
    auto text = read_file(procfs + "/meminfo");
    if (!text) return {};
    std::vector<Metric> out;
    for (const auto& line : split_lines(*text)) {
        auto p = split_ws(line);
        if (p.size() < 2) continue;
        std::string key = p[0];
        if (!key.empty() && key.back() == ':') key.pop_back();
        key = sane(key);
        double value;
        if (!to_double(p[1], value)) continue;
        // Most fields are in kB; convert to bytes so graphs read naturally.
        if (p.size() >= 3 && p[2] == "kB")
            out.push_back(Metric{"node_memory_" + key + "_bytes", "gauge", "From /proc/meminfo."}.add(value * 1024));
        else
            out.push_back(Metric{"node_memory_" + key, "gauge", "From /proc/meminfo."}.add(value));
    }
    return out;
}

static std::vector<Metric> collect_loadavg(const std::string& procfs, const std::string&) {
    auto text = read_file(procfs + "/loadavg");
    if (!text) return {};
    auto f = split_ws(*text);
    if (f.size() < 3) return {};
    std::vector<Metric> out;
    const char* windows[] = {"1", "5", "15"};
    for (int i = 0; i < 3; i++) {
        double v;
        if (to_double(f[i], v))
            out.push_back(Metric{std::string("node_load") + windows[i], "gauge",
                                 std::string("Load average over ") + windows[i] + " minute(s)."}.add(v));
    }
    return out;
}

static std::vector<Metric> collect_netdev(const std::string& procfs, const std::string&) {
    auto text = read_file(procfs + "/net/dev");
    if (!text) return {};
    // Column index within the per-interface counters (receive first, then transmit).
    struct Field { const char* name; int idx; };
    std::vector<Field> fields = {
        {"node_network_receive_bytes_total", 0}, {"node_network_receive_packets_total", 1},
        {"node_network_receive_errs_total", 2}, {"node_network_receive_drop_total", 3},
        {"node_network_transmit_bytes_total", 8}, {"node_network_transmit_packets_total", 9},
        {"node_network_transmit_errs_total", 10}, {"node_network_transmit_drop_total", 11},
    };
    std::map<std::string, Metric> metrics;
    for (auto& f : fields) metrics[f.name] = Metric{f.name, "counter", "From /proc/net/dev."};
    auto lines = split_lines(*text);
    for (size_t i = 2; i < lines.size(); i++) {   // first two lines are headers
        auto pos = lines[i].find(':');
        if (pos == std::string::npos) continue;
        std::string iface = trim(lines[i].substr(0, pos));
        auto cols = split_ws(lines[i].substr(pos + 1));
        if (cols.size() < 16) continue;
        for (auto& f : fields) {
            double v;
            if (to_double(cols[f.idx], v)) metrics[f.name].add(v, {{"device", iface}});
        }
    }
    std::vector<Metric> out;
    for (auto& f : fields) out.push_back(metrics[f.name]);
    return out;
}

static std::vector<Metric> collect_diskstats(const std::string& procfs, const std::string&) {
    auto text = read_file(procfs + "/diskstats");
    if (!text) return {};
    Metric reads{"node_disk_reads_completed_total", "counter", "Reads completed."};
    Metric read_bytes{"node_disk_read_bytes_total", "counter", "Bytes read."};
    Metric writes{"node_disk_writes_completed_total", "counter", "Writes completed."};
    Metric written{"node_disk_written_bytes_total", "counter", "Bytes written."};
    Metric io_time{"node_disk_io_time_seconds_total", "counter", "Seconds spent doing I/O."};
    for (const auto& line : split_lines(*text)) {
        auto f = split_ws(line);
        if (f.size() < 13) continue;
        const std::string& dev = f[2];
        if (is_ignored_disk(dev)) continue;   // loop and ram devices are noise
        std::map<std::string, std::string> labels = {{"device", dev}};
        double v;
        if (to_double(f[3], v)) reads.add(v, labels);
        if (to_double(f[5], v)) read_bytes.add(v * SECTOR_SIZE, labels);
        if (to_double(f[7], v)) writes.add(v, labels);
        if (to_double(f[9], v)) written.add(v * SECTOR_SIZE, labels);
        if (to_double(f[12], v)) io_time.add(v / 1000.0, labels);
    }
    return {reads, read_bytes, writes, written, io_time};
}

static std::vector<Metric> collect_filesystem(const std::string& procfs, const std::string&) {
    auto text = read_file(procfs + "/mounts");
    if (!text) return {};
    Metric size{"node_filesystem_size_bytes", "gauge", "Filesystem size."};
    Metric free_{"node_filesystem_free_bytes", "gauge", "Free space."};
    Metric avail{"node_filesystem_avail_bytes", "gauge", "Space available to non-root."};
    Metric files{"node_filesystem_files", "gauge", "Total inodes."};
    Metric files_free{"node_filesystem_files_free", "gauge", "Free inodes."};
    std::set<std::string> seen;
    for (const auto& line : split_lines(*text)) {
        auto p = split_ws(line);
        if (p.size() < 3) continue;
        const std::string& device = p[0];
        const std::string& mount = p[1];
        const std::string& fstype = p[2];
        if (IGNORED_FSTYPE.count(fstype) || seen.count(mount)) continue;
        seen.insert(mount);
        struct statvfs st;
        if (statvfs(mount.c_str(), &st) != 0) continue;
        std::map<std::string, std::string> labels = {
            {"device", device}, {"mountpoint", mount}, {"fstype", fstype}};
        size.add(static_cast<double>(st.f_blocks) * st.f_frsize, labels);
        free_.add(static_cast<double>(st.f_bfree) * st.f_frsize, labels);
        avail.add(static_cast<double>(st.f_bavail) * st.f_frsize, labels);
        files.add(static_cast<double>(st.f_files), labels);
        files_free.add(static_cast<double>(st.f_ffree), labels);
    }
    return {size, free_, avail, files, files_free};
}

static std::vector<Metric> collect_thermal(const std::string&, const std::string& sysfs) {
    std::string base = sysfs + "/class/thermal";
    DIR* dir = opendir(base.c_str());
    if (!dir) return {};
    std::vector<std::string> zones;
    struct dirent* e;
    while ((e = readdir(dir)) != nullptr) {
        std::string n = e->d_name;
        if (n.rfind("thermal_zone", 0) == 0) zones.push_back(n);
    }
    closedir(dir);
    std::sort(zones.begin(), zones.end());
    Metric temp{"node_thermal_zone_temp", "gauge", "Thermal zone temperature in Celsius."};
    for (const auto& zone : zones) {
        auto raw = read_file(base + "/" + zone + "/temp");
        if (!raw) continue;
        double milli;
        if (!to_double(trim(*raw), milli)) continue;   // sysfs reports millidegrees
        auto type = read_file(base + "/" + zone + "/type");
        temp.add(milli / 1000.0, {{"zone", zone.substr(std::strlen("thermal_zone"))},
                                  {"type", type ? trim(*type) : "unknown"}});
    }
    return {temp};
}

using CollectorFn = std::vector<Metric> (*)(const std::string&, const std::string&);
struct Collector { const char* name; CollectorFn fn; };
static const std::vector<Collector> COLLECTORS = {
    {"cpu", collect_cpu}, {"memory", collect_memory}, {"loadavg", collect_loadavg},
    {"netdev", collect_netdev}, {"diskstats", collect_diskstats},
    {"filesystem", collect_filesystem}, {"thermal", collect_thermal},
};

// ---------------------------------------------------------------- pollers

static void poller_loop(CollectorFn collector, Registry* reg, std::string procfs,
                        std::string sysfs, double interval, std::atomic<bool>* stop,
                        const char* name) {
    while (!stop->load()) {
        try {
            for (auto& m : collector(procfs, sysfs)) reg->set(m);
        } catch (const std::exception& e) {
            // One bad read must not kill the poller. Log it and retry next tick.
            std::fprintf(stderr, "collector %s failed: %s\n", name, e.what());
        }
        // Sleep the interval in small steps so shutdown is quick.
        int steps = static_cast<int>(interval * 10);
        for (int i = 0; i < steps && !stop->load(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

// ---------------------------------------------------------------- http

static void send_all(int fd, const std::string& s) {
    size_t sent = 0;
    while (sent < s.size()) {
        ssize_t n = send(fd, s.data() + sent, s.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

static void handle_client(int fd, Registry* reg) {
    char buf[4096];
    // A GET request line fits in one read; this is a scrape target, not a proxy.
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) { close(fd); return; }
    buf[n] = '\0';
    std::string method, path;
    std::istringstream(std::string(buf)) >> method >> path;

    std::string body, ctype;
    if (path == "/metrics") {
        body = render(reg->snapshot());
        ctype = "text/plain; version=0.0.4; charset=utf-8";
    } else if (path == "/") {
        body = "<html><body><h1>Linux System Monitor</h1><a href=\"/metrics\">metrics</a></body></html>\n";
        ctype = "text/html; charset=utf-8";
    }

    std::string resp;
    if (!ctype.empty()) {
        resp = "HTTP/1.0 200 OK\r\nContent-Type: " + ctype +
               "\r\nContent-Length: " + std::to_string(body.size()) +
               "\r\nConnection: close\r\n\r\n" + body;
    } else {
        resp = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    }
    send_all(fd, resp);
    close(fd);
}

static int run_server(const std::string& host, int port, Registry* reg, std::atomic<bool>* stop) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { std::perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (host.empty() || host == "0.0.0.0") addr.sin_addr.s_addr = INADDR_ANY;
    else inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::perror("bind");
        close(srv);
        return 1;
    }
    listen(srv, 16);
    while (!stop->load()) {
        int fd = accept(srv, nullptr, nullptr);   // interrupted by our signal handler
        if (fd < 0) {
            if (stop->load()) break;
            continue;   // EINTR or a transient accept error, try again
        }
        std::thread(handle_client, fd, reg).detach();   // one thread per scrape
    }
    close(srv);
    return 0;
}

// ---------------------------------------------------------------- signals

static std::atomic<bool>* g_stop = nullptr;
static void on_signal(int) { if (g_stop) g_stop->store(true); }

// ---------------------------------------------------------------- selftest

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { \
    std::fprintf(stderr, "selftest FAIL: %s (line %d)\n", #cond, __LINE__); g_fail = 1; } } while (0)

static std::map<std::string, double> index_samples(const std::vector<Metric>& ms) {
    std::map<std::string, double> out;
    for (const auto& m : ms)
        for (const auto& s : m.samples) out[m.name + render_labels(s.labels)] = s.value;
    return out;
}

static int run_selftest() {
    const std::string P = "fixtures/proc", S = "fixtures/sys";
    std::vector<Metric> all;
    for (const auto& c : COLLECTORS)
        for (auto& m : c.fn(P, S)) all.push_back(m);
    auto m = index_samples(all);

    auto val = [&](const std::string& k) -> double {
        auto it = m.find(k);
        return it == m.end() ? NAN : it->second;
    };
    auto approx = [](double a, double b) { return std::fabs(a - b) < 1e-6; };

    CHECK(approx(val("node_cpu_seconds_total{cpu=\"0\",mode=\"user\"}"), 60.0 / USER_HZ));
    CHECK(approx(val("node_context_switches_total"), 123456));
    CHECK(approx(val("node_boot_time_seconds"), 1700000000));
    CHECK(approx(val("node_forks_total"), 7890));
    CHECK(approx(val("node_procs_running"), 2));
    CHECK(approx(val("node_procs_blocked"), 1));
    CHECK(approx(val("node_memory_MemTotal_bytes"), 16333764.0 * 1024));
    CHECK(approx(val("node_memory_HugePages_Total"), 0));   // no kB unit, stays raw
    CHECK(approx(val("node_load1"), 0.30));
    CHECK(approx(val("node_load15"), 0.20));
    CHECK(approx(val("node_network_receive_bytes_total{device=\"eth0\"}"), 500000));
    CHECK(approx(val("node_network_transmit_bytes_total{device=\"eth0\"}"), 250000));
    CHECK(approx(val("node_network_transmit_drop_total{device=\"eth0\"}"), 4));
    CHECK(approx(val("node_disk_read_bytes_total{device=\"sda\"}"), 2000.0 * 512));
    CHECK(approx(val("node_disk_written_bytes_total{device=\"sda\"}"), 4000.0 * 512));
    CHECK(approx(val("node_disk_io_time_seconds_total{device=\"sda\"}"), 0.060));
    CHECK(m.find("node_disk_reads_completed_total{device=\"loop0\"}") == m.end());  // filtered
    CHECK(approx(val("node_thermal_zone_temp{type=\"x86_pkg_temp\",zone=\"0\"}"), 45.0));

    // A wrong root must not crash, just yields nothing.
    CHECK(collect_cpu("/no/such/dir", "/no/such/dir").empty());
    CHECK(collect_filesystem("/no/such/dir", "/no/such/dir").empty());

    // Renderer: integer prints clean, quotes and newlines are escaped.
    Metric t{"test_metric", "gauge", "help\nwith newline"};
    t.add(3.0, {{"a", "x\"y"}});
    std::string out = render({t});
    CHECK(out.find("# TYPE test_metric gauge") != std::string::npos);
    CHECK(out.find("# HELP test_metric help\\nwith newline") != std::string::npos);
    CHECK(out.find("test_metric{a=\"x\\\"y\"} 3\n") != std::string::npos);

    if (!g_fail) std::printf("selftest OK\n");
    return g_fail;
}

// ---------------------------------------------------------------- main

int main(int argc, char** argv) {
    std::string listen = ":9101", procfs = "/proc", sysfs = "/sys";
    double interval = 5.0;
    bool selftest = false;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--listen" && i + 1 < argc) listen = argv[++i];
        else if (a == "--interval" && i + 1 < argc) interval = std::atof(argv[++i]);
        else if (a == "--procfs" && i + 1 < argc) procfs = argv[++i];
        else if (a == "--sysfs" && i + 1 < argc) sysfs = argv[++i];
        else if (a == "--selftest") selftest = true;
        else { std::fprintf(stderr, "unknown arg: %s\n", a.c_str()); return 2; }
    }

    if (selftest) return run_selftest();

    auto pos = listen.rfind(':');
    std::string host = pos == std::string::npos ? "" : listen.substr(0, pos);
    int port = std::atoi((pos == std::string::npos ? listen : listen.substr(pos + 1)).c_str());

    Registry reg;
    std::atomic<bool> stop{false};
    g_stop = &stop;

    std::signal(SIGPIPE, SIG_IGN);   // a client that hangs up mid-write must not kill us
    // No SA_RESTART, so a signal interrupts accept() and the server loop can exit.
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    std::vector<std::thread> pollers;
    for (const auto& c : COLLECTORS)
        pollers.emplace_back(poller_loop, c.fn, &reg, procfs, sysfs, interval, &stop, c.name);

    std::fprintf(stderr, "serving metrics on %s:%d (interval %.1fs)\n",
                 host.empty() ? "0.0.0.0" : host.c_str(), port, interval);
    int rc = run_server(host, port, &reg, &stop);

    stop.store(true);
    for (auto& t : pollers) t.join();
    std::fprintf(stderr, "shutting down\n");
    return rc;
}
