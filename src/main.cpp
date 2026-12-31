#include <spacesprint/scan.hpp>
#include "volume_layout.hpp"

#include <Windows.h>
#include <Psapi.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <exception>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
using namespace spacesprint;
std::atomic<bool> interrupted = false;

BOOL WINAPI ctrl(DWORD signal) {
    if (signal != CTRL_C_EVENT && signal != CTRL_BREAK_EVENT) return FALSE;
    interrupted.store(true, std::memory_order_relaxed);
    return TRUE;
}

void help() {
    std::cout << "SpaceSprint " SPACESPRINT_VERSION R"(  |  Windows 只读空间扫描
用法   spacesprint.exe <目录或盘符> [选项]
       spacesprint.exe --probe-volume C:

  --backend directory    默认，批量读取目录元数据
  --backend reference    逐文件打开句柄核对元数据
  --backend volume       仅整盘根路径，尝试 NTFS 卷布局，失败时报告并回退
  --threads N            目录读取线程上限，默认至多 4，低寻道开销的 NTFS 整盘至多 8
  --top N                大文件与一级目录各显示至多 N 条，默认 15
  --sort allocated       按分配大小排序，默认值。可选 logical
  --json                 输出 UTF-8 JSON
  --all                  输出每条文件路径与全部目录详情，隐含 --json
  --summary              只输出汇总，仍完成索引与排行计算

Ctrl+C 可取消。默认跳过重解析点，不读取文件内容，不删除或更改文件。
退出码 0 成功，1 参数或根目录错误，2 部分结果，130 用户取消。
)";
}

std::string utf8(std::wstring_view s) {
    if (s.empty()) return {};
    const auto n = static_cast<int>(s.size());
    const int count = WideCharToMultiByte(CP_UTF8, 0, s.data(), n, nullptr, 0, nullptr, nullptr);
    if (!count) throw std::runtime_error("Cannot encode output");
    std::string r(count, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), n, r.data(), count, nullptr, nullptr);
    return r;
}

std::string quote(std::wstring_view s) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char ch : utf8(s)) {
        if (ch == '\\' || ch == '"') out += '\\';
        if (ch < 32) {
            out += "\\u00";
            out += hex[ch >> 4];
            out += hex[ch & 15];
        } else out += static_cast<char>(ch);
    }
    out += '"';
    return out;
}

std::string id_string(const FileId& id) {
    constexpr char hex[] = "0123456789abcdef";
    std::string s;
    s.reserve(32);
    for (auto half : {id.low, id.high}) {
        for (int b = 0; b < 8; ++b, half >>= 8) {
            s += hex[(half >> 4) & 15];
            s += hex[half & 15];
        }
    }
    return s;
}

std::string bytes(std::uint64_t n) {
    if (n == unknown) return "未知";
    constexpr const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double amount = static_cast<double>(n);
    int u = 0;
    while (amount >= 1024 && u < 6) { amount /= 1024; ++u; }
    std::ostringstream out;
    out << std::fixed << std::setprecision(u ? 2 : 0) << amount << ' ' << units[u];
    return out.str();
}

const char* label(Backend b) {
    if (b == Backend::volume) return "volume";
    if (b == Backend::reference) return "reference";
    return "directory";
}

struct Arguments {
    Options scan;
    std::wstring path;
    bool json = false, all = false, summary = false, probe = false;
};

unsigned number(std::wstring_view arg) {
    if (arg.empty()) throw std::invalid_argument("Empty number");
    unsigned n = 0;
    for (auto c : arg) {
        if (c < L'0' || c > L'9') throw std::invalid_argument("Expected an unsigned number");
        const auto d = static_cast<unsigned>(c - L'0');
        if (n > (std::numeric_limits<unsigned>::max() - d) / 10)
            throw std::invalid_argument("Number out of range");
        n = 10 * n + d;
    }
    return n;
}

Arguments parse(int argc, wchar_t** argv) {
    Arguments a;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        const auto value = [&]() -> std::wstring_view {
            if (++i == argc) throw std::invalid_argument("Option requires an argument");
            return argv[i];
        };
        if (arg == L"--json") a.json = true;
        else if (arg == L"--all") a.json = a.all = true;
        else if (arg == L"--summary") a.summary = true;
        else if (arg == L"--probe-volume") a.probe = true;
        else if (arg == L"--top") a.scan.top = number(value());
        else if (arg == L"--threads") {
            a.scan.workers = number(value());
            if (a.scan.workers < 1 || a.scan.workers > 64)
                throw std::invalid_argument("Use 1 to 64 directory workers");
        } else if (arg == L"--sort") {
            const auto mode = value();
            if (mode == L"allocated") a.scan.sort = SortBy::allocated;
            else if (mode == L"logical") a.scan.sort = SortBy::logical;
            else throw std::invalid_argument("Unknown sort field");
        } else if (arg == L"--backend") {
            const auto b = value();
            if (b == L"directory") a.scan.backend = Backend::directory;
            else if (b == L"reference") a.scan.backend = Backend::reference;
            else if (b == L"volume") a.scan.backend = Backend::volume;
            else throw std::invalid_argument("Unknown backend");
        } else if (arg.starts_with(L"--") || !a.path.empty()) {
            throw std::invalid_argument("Unexpected argument. See --help");
        } else a.path = arg;
    }
    if (a.path.empty()) throw std::invalid_argument("A directory path is required");
    if (a.all && a.summary) throw std::invalid_argument("Choose --all or --summary");
    a.scan.cancelled = [] { return interrupted.load(std::memory_order_relaxed); };
    return a;
}

struct Memory {
    std::uint64_t working_set;
    std::uint64_t commit;
};
Memory memory() {
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof(pm);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm)))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "GetProcessMemoryInfo");
    return {pm.PeakWorkingSetSize, pm.PeakPagefileUsage};
}

std::vector<Index> directory_list(const Snapshot& s, const Arguments& args) {
    std::vector<Index> dirs;
    for (Index i = 1; i < s.directories.size(); ++i) {
        if (args.all || !s.directories[i].parent) dirs.push_back(i);
    }
    if (!args.all) {
        const auto count = (std::min)(dirs.size(), args.scan.top);
        const auto score = [&](Index i) {
            const auto& b = s.directories[i].usage.unique;
            return args.scan.sort == SortBy::logical ? b.logical : b.allocated;
        };
        std::partial_sort(dirs.begin(), dirs.begin() + count, dirs.end(), [&](Index a, Index b) {
            if (score(a) != score(b)) return score(a) > score(b);
            return s.directories[a].name < s.directories[b].name;
        });
        dirs.resize(count);
    }
    return dirs;
}

std::string numeric(std::uint64_t value) { return value == unknown ? "null" : std::to_string(value); }

void usage_json(const Usage& u) {
    std::cout << "{\"paths\":" << u.paths << ",\"files\":" << u.files
        << ",\"folders\":" << u.folders << ",\"reparse\":" << u.reparse
        << ",\"errors\":" << u.errors << ",\"unknown_ids\":" << u.unknown_ids
        << ",\"unknown_sizes\":" << u.unknown_sizes
        << ",\"logical\":" << u.unique.logical << ",\"allocated\":" << u.unique.allocated
        << ",\"path_logical\":" << u.by_path.logical << ",\"path_allocated\":" << u.by_path.allocated
        << ",\"shared_here_logical\":" << u.shared_here.logical
        << ",\"shared_here_allocated\":" << u.shared_here.allocated << '}';
}

void file_json(const Snapshot& s, Index entry) {
    const auto& f = s.files[s.entries[entry].file];
    std::cout << "{\"path\":" << quote(s.entry_path(entry)) << ",\"id\":\"" << id_string(f.id)
        << "\",\"logical\":" << numeric(f.logical) << ",\"allocated\":" << numeric(f.allocated)
        << ",\"charged_to\":" << quote(s.directory_path(f.charged_to)) << '}';
}

void print_json(const Snapshot& s, const Arguments& args, const Memory& mem, const std::vector<Index>& dirs) {
    std::cout << std::fixed << std::setprecision(3) << std::boolalpha;
    std::cout << "{\"root\":" << quote(s.root) << ",\"requested\":\"" << label(args.scan.backend)
        << "\",\"backend\":\"" << label(s.backend) << "\",\"workers\":" << s.workers
        << ",\"complete\":" << s.complete() << ",\"cancelled\":" << s.cancelled
        << ",\"volume_error\":" << s.volume_error << ",\"volume_stage\":" << quote(s.volume_stage)
        << ",\"fallback_directories\":" << s.fallback_directories << ",\"metadata_queries\":" << s.metadata_queries
        << ",\"directory_ids_from_page\":" << s.directory_ids_from_page
        << ",\"reused_name_bytes\":" << s.reused_name_bytes
        << ",\"shared_files\":" << s.shared_files << ",\"usage\":";
    usage_json(s.usage());
    std::cout << ",\"first_file_ms\":" << s.first_file_ms << ",\"enumerate_ms\":" << s.enumerate_ms
        << ",\"elapsed_ms\":" << s.elapsed_ms << ",\"peak_working_set\":" << mem.working_set
        << ",\"peak_commit\":" << mem.commit;
    if (!args.summary) {
        std::cout << ",\"directories\":[";
        bool comma = false;
        for (const auto i : dirs) {
            if (comma) std::cout << ',';
            std::cout << "{\"path\":" << quote(s.directory_path(i)) << ",\"usage\":";
            usage_json(s.directories[i].usage);
            std::cout << '}';
            comma = true;
        }
        std::cout << "],\"largest\":[";
        comma = false;
        for (auto i : s.largest) {
            if (comma) std::cout << ',';
            file_json(s, s.files[i].first_entry);
            comma = true;
        }
        std::cout << ']';
        if (args.all) {
            std::cout << ",\"entries\":[";
            for (Index i = 0; i < s.entries.size(); ++i) {
                if (i) std::cout << ',';
                file_json(s, i);
            }
            std::cout << ']';
        }
    }
    std::cout << ",\"issues\":[";
    for (std::size_t i = 0; i < s.issues.size(); ++i) {
        if (i) std::cout << ',';
        const auto& issue = s.issues[i];
        std::cout << "{\"path\":" << quote(issue.path) << ",\"operation\":" << quote(issue.operation)
            << ",\"error\":" << issue.error << '}';
    }
    std::cout << "]}\n";
}

void print_text(const Snapshot& s, const Arguments& args, const Memory& mem, const std::vector<Index>& dirs) {
    const auto& u = s.usage();
    std::cout << "SpaceSprint  ·  " << utf8(s.root) << "  [" << label(s.backend) << ", " << s.workers << " 线程]\n";
    if (s.volume_error) std::cout << "整卷模式不可用，已回退目录扫描。"
        << utf8(s.volume_stage) << " (Win32 " << s.volume_error << ")\n";
    std::cout << (s.cancelled ? "已取消" : s.complete() ? "扫描完成" : "部分结果")
        << "    文件路径 " << u.paths << "    去重文件 " << u.files << "    子目录 " << u.folders
        << "    跳过重解析点 " << u.reparse << "    错误 " << u.errors
        << "\n分配大小 " << bytes(u.unique.allocated) << "    逻辑大小 " << bytes(u.unique.logical)
        << "    多路径文件 " << s.shared_files << "    未知大小 " << u.unknown_sizes << "    未知身份 " << u.unknown_ids
        << "\n引擎耗时 " << std::fixed << std::setprecision(2) << s.elapsed_ms
        << " ms    峰值工作集 " << bytes(mem.working_set) << "    峰值提交 " << bytes(mem.commit) << '\n';
    if (!args.summary) {
        if (!dirs.empty()) std::cout << "\n        分配大小        逻辑大小    一级目录\n";
        for (auto i : dirs) {
            const auto& d = s.directories[i];
            std::cout << std::setw(16) << bytes(d.usage.unique.allocated) << std::setw(16)
                << bytes(d.usage.unique.logical) << "    " << utf8(d.name) << '\n';
        }
        if (!s.largest.empty()) std::cout << "\n        分配大小        逻辑大小    大文件\n";
        for (auto i : s.largest) {
            const auto& f = s.files[i];
            std::cout << std::setw(16) << bytes(f.allocated) << std::setw(16)
                << bytes(f.logical) << "    " << utf8(s.entry_path(f.first_entry)) << '\n';
        }
    }
    for (const auto& i : s.issues) std::cout << "  [" << utf8(i.operation) << " / " << i.error << "] " << utf8(i.path) << '\n';
}

struct ConsoleEncoding {
    UINT previous = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_CHAR ? GetConsoleOutputCP() : 0;
    ConsoleEncoding() { if (previous && previous != CP_UTF8) SetConsoleOutputCP(CP_UTF8); }
    ~ConsoleEncoding() {
        std::cout.flush();
        std::cerr.flush();
        if (previous && previous != CP_UTF8) SetConsoleOutputCP(previous);
    }
};
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_DISK)
        std::setvbuf(stdout, nullptr, _IOFBF, 65536);
    ConsoleEncoding encoding;
    try {
        if (argc <= 1 || (argc == 2 && std::wstring_view(argv[1]) == L"--help")) { help(); return 0; }
        const auto args = parse(argc, argv);
        if (args.probe) {
            if (args.path.size() != 2 || !std::iswalpha(args.path.front()) || args.path.back() != L':')
                throw std::invalid_argument("Use --probe-volume C:");
            const auto status = spacesprint::layout::probe(args.path.front());
            std::cout << "{\"drive\":" << quote(args.path) << ",\"can_open_read_only\":"
                << (status.error ? "false" : "true") << ",\"error\":" << status.error << "}\n";
            return 0;
        }
        SetConsoleCtrlHandler(ctrl, TRUE);
        const auto snapshot = spacesprint::scan(args.path, args.scan);
        const auto dirs = directory_list(snapshot, args);
        const auto mem = memory();
        if (args.json) print_json(snapshot, args, mem, dirs);
        else print_text(snapshot, args, mem, dirs);
        return snapshot.cancelled ? 130 : snapshot.complete() ? 0 : 2;
    } catch (const std::system_error& e) {
        std::cerr << "SpaceSprint: " << e.what() << " (Win32 " << e.code().value() << ")\n";
    } catch (const std::exception& e) {
        std::cerr << "SpaceSprint: " << e.what() << '\n';
    }
    return 1;
}
