#include "symbols.h"

#include <cxxabi.h>
#include <elf.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>

extern char** environ;

namespace lockwhatif {
namespace {

struct Mapping {
  std::uint64_t begin, end, offset;
  std::string path;
};

std::string demangle(const char* s) {
  int status = 0;
  std::unique_ptr<char, void (*)(void*)> d(abi::__cxa_demangle(s, nullptr, nullptr, &status),
                                           std::free);
  return status == 0 && d ? d.get() : s;
}

// The parts of an ELF file needed here: segment layout and data symbols.
class ElfFile {
 public:
  static std::optional<ElfFile> open(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    struct stat st {};
    void* mem = MAP_FAILED;
    if (fstat(fd, &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(Elf64_Ehdr)))
      mem = mmap(nullptr, static_cast<std::size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (mem == MAP_FAILED) return std::nullopt;
    ElfFile f;
    f.parse(static_cast<const char*>(mem), static_cast<std::size_t>(st.st_size));
    munmap(mem, static_cast<std::size_t>(st.st_size));
    return f;
  }

  std::optional<std::uint64_t> file_offset_to_address(std::uint64_t offset) const {
    for (const auto& s : segments_)
      if (offset >= s.offset && offset < s.offset + s.memsz) return offset - s.offset + s.vaddr;
    return std::nullopt;
  }

  // Load bias of the module, given one of its mappings.
  std::optional<std::uint64_t> bias(const Mapping& m) const {
    for (const auto& s : segments_) {
      const std::uint64_t page = 4096;
      if ((s.offset & ~(page - 1)) == m.offset) return m.begin - (s.vaddr & ~(page - 1));
    }
    return std::nullopt;
  }

  std::optional<std::string> object_at(std::uint64_t address, std::uint64_t& offset) const {
    auto it = objects_.upper_bound(address);
    if (it == objects_.begin()) return std::nullopt;
    --it;
    if (address >= it->first + it->second.size) return std::nullopt;
    offset = address - it->first;
    return it->second.name;
  }

 private:
  struct Segment { std::uint64_t offset, vaddr, memsz; };
  struct Object { std::uint64_t size; std::string name; };
  std::vector<Segment> segments_;
  std::map<std::uint64_t, Object> objects_;

  void parse(const char* p, std::size_t size) {
    Elf64_Ehdr h;
    std::memcpy(&h, p, sizeof(h));
    if (std::memcmp(h.e_ident, ELFMAG, SELFMAG) != 0 || h.e_ident[EI_CLASS] != ELFCLASS64) return;
    auto fits = [&](std::uint64_t off, std::uint64_t len) { return off <= size && len <= size - off; };
    for (int i = 0; i < h.e_phnum; ++i) {
      const std::uint64_t at = h.e_phoff + static_cast<std::uint64_t>(i) * sizeof(Elf64_Phdr);
      if (!fits(at, sizeof(Elf64_Phdr))) return;
      Elf64_Phdr ph;
      std::memcpy(&ph, p + at, sizeof(ph));
      if (ph.p_type == PT_LOAD) segments_.push_back({ph.p_offset, ph.p_vaddr, ph.p_memsz});
    }
    std::vector<Elf64_Shdr> sections(h.e_shnum);
    if (h.e_shnum == 0 || !fits(h.e_shoff, sections.size() * sizeof(Elf64_Shdr))) return;
    std::memcpy(sections.data(), p + h.e_shoff, sections.size() * sizeof(Elf64_Shdr));
    for (const auto& s : sections) {
      if (s.sh_type != SHT_SYMTAB && s.sh_type != SHT_DYNSYM) continue;
      if (s.sh_link >= sections.size() || !fits(s.sh_offset, s.sh_size)) continue;
      const auto& names = sections[s.sh_link];
      if (!fits(names.sh_offset, names.sh_size) || names.sh_size == 0) continue;
      for (std::uint64_t i = 0; i < s.sh_size / sizeof(Elf64_Sym); ++i) {
        Elf64_Sym sym;
        std::memcpy(&sym, p + s.sh_offset + i * sizeof(sym), sizeof(sym));
        if (ELF64_ST_TYPE(sym.st_info) != STT_OBJECT || sym.st_size == 0) continue;
        if (sym.st_name >= names.sh_size) continue;
        const char* name = p + names.sh_offset + sym.st_name;
        if (std::memchr(name, 0, names.sh_size - sym.st_name) == nullptr) continue;
        objects_[sym.st_value] = {sym.st_size, demangle(name)};
      }
    }
  }
};

std::vector<Mapping> read_maps(const Trace& t) {
  std::vector<Mapping> out;
  std::ifstream in(t.dir / (std::to_string(t.pid) + ".maps"));
  for (std::string line; std::getline(in, line);) {
    Mapping m{};
    char perms[8];
    int consumed = 0;
    unsigned long b, e, o;
    if (std::sscanf(line.c_str(), "%lx-%lx %7s %lx %*s %*s %n", &b, &e, perms, &o, &consumed) < 4)
      continue;
    m.begin = b;
    m.end = e;
    m.offset = o;
    if (consumed > 0 && static_cast<std::size_t>(consumed) < line.size())
      m.path = line.substr(static_cast<std::size_t>(consumed));
    out.push_back(m);
  }
  return out;
}

// Runs a program without a shell and returns its standard output.
std::string run_tool(const std::vector<std::string>& args) {
  int fds[2];
  if (pipe2(fds, O_CLOEXEC) != 0) return "";
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  std::vector<char*> argv;
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  std::string out;
  if (rc == 0) {
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0) out.append(buf, static_cast<std::size_t>(n));
    int status;
    waitpid(pid, &status, 0);
  }
  close(fds[0]);
  return out;
}

struct Frame {
  std::string function, where;
  bool system_header = false;
};

// Code that only passes a lock call on: library internals, and classes such as MutexLock that
// projects wrap around a mutex. Naming those would give every lock the same name.
bool is_wrapper(const Frame& frame) {
  if (frame.system_header) return true;
  const std::string& f = frame.function;
  std::string last = f.substr(0, f.find('('));
  if (auto colon = last.rfind(':'); colon != std::string::npos) last.erase(0, colon + 1);
  for (char& c : last) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (const char* w : {"lock", "mutexlock", "lockguard", "scopedlock", "autolock", "acquire",
                        "readerlock", "writerlock", "mutex_lock"})
    if (last == w) return true;
  for (const char* prefix : {"std::", "__gthread", "__gnu_cxx::", "pthread_", "void std::", "bool std::"})
    if (f.starts_with(prefix)) return true;
  return f.empty() || f == "??" || f == "start_thread" ||
         f == "execute_native_thread_routine" || f == "clone3" || f == "__clone3";
}

// "ns::Cache::get(std::string const&) const" -> "ns::Cache::get"
std::string short_name(std::string f) {
  constexpr std::string_view anon = "(anonymous namespace)::";
  for (std::size_t at; (at = f.find(anon)) != std::string::npos;) f.erase(at, anon.size());
  int angle = 0;
  for (std::size_t i = 0; i < f.size(); ++i) {
    if (f[i] == '<') ++angle;
    if (f[i] == '>') --angle;
    if (f[i] == '(' && angle == 0 && i > 0)
      return f.substr(0, i);
  }
  return f;
}

class Symbolizer {
 public:
  explicit Symbolizer(const Trace& t) : maps_(read_maps(t)) {}

  const Mapping* find(std::uint64_t a) const {
    for (const auto& m : maps_)
      if (a >= m.begin && a < m.end) return &m;
    return nullptr;
  }

  const ElfFile* elf(const std::string& path) {
    auto it = files_.find(path);
    if (it == files_.end()) it = files_.emplace(path, ElfFile::open(path)).first;
    return it->second ? &*it->second : nullptr;
  }

  // The global variable containing `a`. Zero-initialized data lies in an anonymous mapping
  // right after the module's last file mapping, so fall back to the nearest module below.
  std::optional<std::string> variable(std::uint64_t a, std::uint64_t& offset) {
    std::set<std::string> tried;
    for (auto m = maps_.rbegin(); m != maps_.rend(); ++m) {
      if (m->begin > a || m->path.empty() || m->path[0] != '/') continue;
      if (!tried.insert(m->path).second) continue;
      if (const ElfFile* f = elf(m->path)) {
        // The lowest mapping is a module's first segment; later ones may be split by RELRO.
        const auto lowest = std::find_if(maps_.begin(), maps_.end(),
                                         [&](const Mapping& x) { return x.path == m->path; });
        if (auto bias = f->bias(*lowest)) {
          if (auto name = f->object_at(a - *bias, offset)) return name;
        }
      }
      if (tried.size() >= 2) break;
    }
    return std::nullopt;
  }

  std::vector<Frame> frames(std::uint64_t return_address) {
    const std::uint64_t a = return_address - 1;  // inside the call instruction
    const Mapping* m = find(a);
    if (m == nullptr || m->path.empty() || m->path[0] != '/') return {};
    const ElfFile* f = elf(m->path);
    if (f == nullptr) return {};
    auto address = f->file_offset_to_address(a - m->begin + m->offset);
    if (!address) return {};
    char hex[32];
    std::snprintf(hex, sizeof(hex), "0x%lx", static_cast<unsigned long>(*address));
    std::istringstream in(run_tool({"addr2line", "-f", "-C", "-i", "-e", m->path, hex}));
    std::vector<Frame> out;
    Frame fr;
    while (std::getline(in, fr.function) && std::getline(in, fr.where)) {
      if (auto sp = fr.where.find(' '); sp != std::string::npos) fr.where.resize(sp);
      fr.system_header = fr.where.starts_with("/usr/include/") ||
                         fr.where.find("/include/c++/") != std::string::npos;
      if (auto slash = fr.where.rfind('/'); slash != std::string::npos)
        fr.where = fr.where.substr(slash + 1);
      if (fr.where.starts_with("??")) fr.where.clear();
      out.push_back(fr);
    }
    return out;
  }

 private:
  std::vector<Mapping> maps_;
  std::map<std::string, std::optional<ElfFile>> files_;
};

}  // namespace

void name_locks(const Trace& trace, Program& program) {
  Symbolizer sym(trace);
  std::map<std::uint64_t, std::string> site_names;
  auto name_site = [&](std::uint64_t site) -> std::string {
    auto it = site_names.find(site);
    if (it != site_names.end()) return it->second;
    std::string name;
    std::vector<std::uint64_t> stack{site};
    if (auto s = trace.stacks.find(site); s != trace.stacks.end() && !s->second.empty())
      stack = s->second;
    for (std::uint64_t pc : stack) {
      const std::vector<Frame> frames = sym.frames(pc);
      // Code without a name is most likely the caller being looked for. Walking on would name
      // the lock after whatever started the thread.
      if (frames.empty() || frames[0].function == "??") break;
      for (const Frame& f : frames) {
        if (is_wrapper(f)) continue;
        name = "lock in " + short_name(f.function);
        if (!f.where.empty()) name += " (" + f.where + ")";
        break;
      }
      if (!name.empty()) break;
    }
    // Only library code has names, as in a stripped program. Naming the lock after that would
    // merge unrelated locks into one, so use the address of the call.
    if (name.empty()) {
      char hex[48];
      const Mapping* m = sym.find(site);
      std::snprintf(hex, sizeof(hex), "0x%lx",
                    static_cast<unsigned long>(m != nullptr ? site - m->begin + m->offset : site));
      name = "lock at ";
      if (m != nullptr && !m->path.empty())
        name += m->path.substr(m->path.rfind('/') + 1) + "+";
      name += hex;
    }
    return site_names[site] = name;
  };

  std::map<std::string, std::uint32_t> groups;
  program.groups.clear();
  for (LockInfo& l : program.locks) {
    std::uint64_t offset = 0;
    std::string group;
    if (auto v = sym.variable(l.address, offset)) {
      group = l.name = short_name(*v);
      if (offset != 0) l.name += "+" + std::to_string(offset);
    } else {
      group = l.name = name_site(l.top_site);
    }
    auto [it, fresh] = groups.emplace(group, static_cast<std::uint32_t>(program.groups.size()));
    if (fresh) program.groups.push_back(group);
    l.group = it->second;
  }
}

}  // namespace lockwhatif
