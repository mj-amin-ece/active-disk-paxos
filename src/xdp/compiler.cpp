#include "xdp/compiler.h"

#include "utils/error.h"
#include "utils/fnv.h"
#include "utils/logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fmt/format.h>
#include <fstream>
#include <iterator>
#include <memory>
#include <spawn.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

/*
 * The runtime compiler's process handling and store (layer 6, xdp): clang spawned without a shell, its output
 * drained and its exit reaped through interruptions. An object is kept in the store under the key of its source and
 * the flags. A source clang rejects is kept under the store's `rejected/`, and the source of a node without clang
 * under `missing/`.
 */

extern char **environ;  // NOLINT(readability-redundant-declaration): the POSIX environment, for posix_spawnp

namespace commpass::xdp {

namespace {
/**
 * Read everything from a descriptor to EOF, retrying an interrupted read. A read that gives up on EINTR would make
 * the caller close the pipe while clang is still writing to it, and clang would die of SIGPIPE.
 */
std::string drain(int fd) {
  std::string out;
  std::array<char, 4096> chunk{};
  for (;;) {
    const ssize_t n = read(fd, chunk.data(), chunk.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    out.append(chunk.data(), static_cast<std::size_t>(n));
  }
  return out;
}

/**
 * Wait for the child, retrying an interrupted wait: a signal without SA_RESTART returns -1/EINTR. An unchecked
 * waitpid would leave a zeroed status that reads as success while clang is still writing.
 */
int reap(pid_t pid) {
  int status = 0;
  while (waitpid(pid, &status, 0) == -1) {
    if (errno != EINTR) {
      throw EnvironmentError(ErrorCode::XDP_COMPILE, fmt::format("waitpid({}) failed: {}", pid, strerror(errno)));
    }
  }
  return status;
}

/**
 * Runs `argv` as a child process, without a shell, with stdin from /dev/null and one of its output streams captured.
 * \param captured_fd the child's stream to capture: STDOUT_FILENO or STDERR_FILENO
 * \return the wait status and the captured text
 * \throws `ConfigError` (`compiler-missing`) when the command is not installed.
 * \throws `EnvironmentError` (`xdp-compile`) when the pipe, the spawn or the wait fails.
 */
std::pair<int, std::string> spawn(const std::vector<std::string> &argv, int captured_fd) {
  std::vector<char *> args;
  args.reserve(argv.size() + 1);
  for (const auto &argument : argv) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): posix_spawn's argv is char *const []
    args.push_back(const_cast<char *>(argument.c_str()));
  }
  args.push_back(nullptr);

  std::array<int, 2> out_pipe{};
  if (pipe(out_pipe.data()) != 0) {
    throw EnvironmentError(ErrorCode::XDP_COMPILE, fmt::format("pipe() failed: {}", strerror(errno)));
  }

  // The child's captured stream is the pipe's write end, and its stdin is /dev/null.
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
  posix_spawn_file_actions_adddup2(&actions, out_pipe[1], captured_fd);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

  pid_t pid = 0;
  const int rc = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(out_pipe[1]);
  if (rc != 0) {
    close(out_pipe[0]);
    if (rc == ENOENT) {
      // The one refusal a node without clang meets; `compile` completes the sentence with the store, the kept source
      // and the ways out.
      throw ConfigError(ErrorCode::COMPILER_MISSING, fmt::format("{} is not installed ({})", argv[0], strerror(rc)));
    }
    throw EnvironmentError(ErrorCode::XDP_COMPILE, fmt::format("cannot run {}: {}", argv[0], strerror(rc)));
  }

  const std::string text = drain(out_pipe[0]);
  close(out_pipe[0]);
  return {reap(pid), text};
}

/** Run clang with its stderr captured. */
std::pair<int, std::string> run(const std::vector<std::string> &argv) {
  return spawn(argv, STDERR_FILENO);
}

/** clang's version banner, once per process; throws when clang cannot be run. */
const std::string &clang_version() {
  static const std::string BANNER = [] {
    const auto [status, banner] = spawn({"clang", "--version"}, STDOUT_FILENO);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      throw EnvironmentError(ErrorCode::XDP_COMPILE, "clang is not installed (clang --version failed)");
    }
    return banner;
  }();
  return BANNER;
}

/** Debian/Ubuntu multiarch include directory (e.g. x86_64-linux-gnu), empty elsewhere. */
const std::string &multiarch() {
  static const std::string DIRECTORY = [] {
    // clang -target bpf does not add the host's multiarch directory itself, and <string.h> then fails to resolve on
    // Debian and Ubuntu.
    // NOLINTNEXTLINE(cert-env33-c,bugprone-command-processor): a fixed probe, no user input
    const std::unique_ptr<FILE, int (*)(FILE *)> pipe(popen("gcc -print-multiarch 2>/dev/null", "r"), pclose);
    std::array<char, 128> chunk{};
    std::string out;
    if (pipe && fgets(chunk.data(), chunk.size(), pipe.get()) != nullptr) {
      out = chunk.data();
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
      out.pop_back();
    }
    return out;
  }();
  return DIRECTORY;
}

std::vector<std::uint8_t> read_file(const std::filesystem::path &path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

/** The flags clang compiles a routine with; part of the store's key (\see Compiler::key_of). */
constexpr std::string_view COMPILE_FLAGS = "-g -O2 -target bpf -c -x c";

/** The flags as clang's arguments, after the command. */
std::vector<std::string> flags_argv() {
  std::vector<std::string> argv{"clang"};
  std::size_t start = 0;
  while (start < COMPILE_FLAGS.size()) {
    const std::size_t end = COMPILE_FLAGS.find(' ', start);
    argv.emplace_back(
        COMPILE_FLAGS.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 1;
  }
  return argv;
}

/** The four bytes every ELF object opens with: what the store may serve. */
constexpr std::array<std::uint8_t, 4> ELF_MAGIC{0x7f, 'E', 'L', 'F'};

/** Whether `object` opens with the ELF magic. */
bool is_elf(const std::vector<std::uint8_t> &object) {
  return object.size() >= ELF_MAGIC.size() && std::equal(ELF_MAGIC.begin(), ELF_MAGIC.end(), object.begin());
}

/**
 * Builds the message of the `compiler-missing` error and keeps the source under the store's `missing/`, for a compile
 * elsewhere. The source carries this node's port, position and peers, so no other node's store serves it. The message
 * names the kept source and the object's name to place.
 * \param corrupt the stored object that is not an ELF; empty when the store holds none
 * \param why what the spawn said of clang, the message's opening
 */
std::string missing_message(const std::filesystem::path &dir, std::uint64_t key, const std::string &source,
                            const std::filesystem::path &corrupt, const char *why) {
  const auto kept = dir / "missing" / fmt::format("{:016x}.c", key);
  const auto object_path = dir / fmt::format("{:016x}.o", key);

  // Keep the source, or say that it could not be kept.
  std::error_code file_error;
  std::filesystem::create_directories(kept.parent_path(), file_error);
  std::string where;
  if (std::ofstream out(kept, std::ios::binary); out && !file_error) {
    out << source;
    where = fmt::format(
        "compile the source kept at {} elsewhere (clang {} {} -o {}; it carries this node's port, position and peers, so no other node's store serves it) and place the object",
        kept.string(), COMPILE_FLAGS, kept.string(), object_path.string());
  } else {
    where = fmt::format("the source could not be kept at {} (is the store writable?)", kept.string());
  }

  const std::string what = corrupt.empty()
      ? fmt::format("the kernel-side routine's program {} is not in the store at {}", object_path.filename().string(),
                    dir.string())
      : fmt::format("the object at {} is not an ELF object", corrupt.string());
  return fmt::format("{} and {}: install clang, or {}, or use the routine's user-space twin", why, what, where);
}

/** Per-process, per-call suffix for the temporary files of one compile: two compiles of one source must never share a
 * name. */
std::string unique_suffix() {
  static std::atomic<unsigned> counter{0};
  return fmt::format("{}.{}", getpid(), counter.fetch_add(1));
}
}  // namespace

std::uint64_t Compiler::fingerprint(std::string_view text) {
  return utils::fnv1a_64(text);  // FNV-1a, 64 bits (utils/fnv.h)
}

std::string_view Compiler::compile_flags() noexcept {
  return COMPILE_FLAGS;
}

std::uint64_t Compiler::key_of(std::string_view source) {
  return fingerprint(std::string(source) + "\n" + std::string(COMPILE_FLAGS));
}

std::filesystem::path Compiler::cache_dir() {
  if (const char *dir = std::getenv("COMMPASS_XDP_CACHE"); dir != nullptr && *dir != '\0') {
    return dir;
  }
  if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && *xdg != '\0') {
    return std::filesystem::path(xdg) / "commpass" / "xdp";
  }
  if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path(home) / ".cache" / "commpass" / "xdp";
  }
  return std::filesystem::temp_directory_path() / "commpass-xdp";
}

namespace {
/**
 * Compiles a source the store cannot serve: runs clang on a temporary file and places the object by a rename.
 * \param stored the object's path in the store, `<key>.o` under `dir`
 * \return the object's bytes, read back from the store
 * \throws `ConfigError` (`compiler-missing`) when clang is not installed.
 * \throws `EnvironmentError` (`xdp-compile`) when clang rejects the source or cannot be run, or the store cannot be
 *         written.
 */
std::vector<std::uint8_t> compile_fresh(const std::string &source, std::uint64_t key, const std::filesystem::path &dir,
                                        const std::filesystem::path &stored) {
  std::error_code file_error;

  // A node without clang throws `ConfigError` (`compiler-missing`) here, or at the compile below.
  const std::string &version = clang_version();
  const std::string &multiarch_dir = multiarch();

  // The filesystem calls take an error_code throughout. A refusal is then an `xdp-compile` error with its reason,
  // not a bare filesystem_error out of a registration.
  std::filesystem::create_directories(dir, file_error);
  if (file_error) {
    throw EnvironmentError(
        ErrorCode::XDP_COMPILE,
        fmt::format("the XDP cache directory {} cannot be made: {}", dir.string(), file_error.message()));
  }

  // Temporary names are unique per compile: two processes (or threads) compiling the same source at once must not
  // read each other's half-written object or find their source removed. The final rename is atomic and
  // last-writer-wins with identical content.
  const std::string suffix = unique_suffix();
  const auto source_path = dir / fmt::format("{:016x}.{}.c", key, suffix);
  const auto object_path = dir / fmt::format("{:016x}.{}.o.tmp", key, suffix);
  {
    std::ofstream out(source_path, std::ios::binary);
    out << source;
    if (!out) {
      throw EnvironmentError(
          ErrorCode::XDP_COMPILE,
          fmt::format("the generated program cannot be written to {} (is the cache directory writable?)",
                      source_path.string()));
    }
  }

  // clang's arguments: the flags, the multiarch include directory where there is one, the source, the object.
  std::vector<std::string> argv = flags_argv();
  if (!multiarch_dir.empty()) {
    argv.emplace_back("-idirafter");
    argv.emplace_back("/usr/include/" + multiarch_dir);
  }
  argv.emplace_back(source_path.string());
  argv.emplace_back("-o");
  argv.emplace_back(object_path.string());

  const auto [status, diagnostics] = run(argv);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    std::filesystem::remove(object_path, file_error);

    // The source is kept under the store's `rejected/`, for the reader of the diagnostics. A generated program names
    // its fields by offset, and the line clang points at is only readable with the text.
    const auto kept = dir / "rejected" / fmt::format("{:016x}.c", key);
    std::filesystem::create_directories(kept.parent_path(), file_error);
    if (!file_error) {
      std::filesystem::rename(source_path, kept, file_error);
    }
    const std::string where = file_error
        ? fmt::format("the generated program could not be kept at {}: {}", kept.string(), file_error.message())
        : fmt::format("the generated program is kept at {}", kept.string());
    throw EnvironmentError(ErrorCode::XDP_COMPILE,
                           fmt::format("clang rejected the generated program (status {}):\n{}\n{}",
                                       WIFEXITED(status) ? WEXITSTATUS(status) : -1, diagnostics, where));
  }

  std::filesystem::remove(source_path, file_error);  // best effort: a source left behind is a stray file, not a failure
  if (!diagnostics.empty()) {
    Logger::get().debug("clang: {}", diagnostics);
  }

  std::filesystem::rename(object_path, stored, file_error);  // atomic: a reader never sees a partial object
  if (file_error) {
    throw EnvironmentError(ErrorCode::XDP_COMPILE,
                           fmt::format("the compiled program cannot be placed in the cache at {}: {}", stored.string(),
                                       file_error.message()));
  }

  // A note beside the object says what produced it, for the reader of the store: the compiler's banner and the
  // multiarch directory. It is written on a best effort. The key is the source and the flags, not the compiler's
  // version, so the store serves the same object after a clang upgrade.
  if (std::ofstream note(dir / fmt::format("{:016x}.clang", key)); note) {
    note << version << multiarch_dir << '\n';
  }

  return read_file(stored);
}
}  // namespace

std::vector<std::uint8_t> Compiler::compile(const std::string &source) {
  const auto key = key_of(source);
  const auto dir = cache_dir();
  const auto stored = dir / fmt::format("{:016x}.o", key);

  std::error_code file_error;
  const bool present = std::filesystem::exists(stored, file_error);
  if (file_error) {
    throw EnvironmentError(ErrorCode::XDP_COMPILE,
                           fmt::format("the store at {} cannot be searched: {}", dir.string(), file_error.message()));
  }

  // A hit needs no compiler. An object that is not an ELF (a copy gone wrong) is not served: it is compiled again,
  // or named in the error when clang is missing.
  bool corrupt = false;
  if (present) {
    std::vector<std::uint8_t> object = read_file(stored);
    if (is_elf(object)) {
      return object;
    }
    corrupt = true;
  }

  try {
    return compile_fresh(source, key, dir, stored);
  } catch (const ConfigError &missing) {
    if (missing.code() != ErrorCode::COMPILER_MISSING) {
      throw;
    }
    // clang could not be run, at its banner or at the compile. The message names the store, the kept source and the
    // ways out.
    throw ConfigError(ErrorCode::COMPILER_MISSING,
                      missing_message(dir, key, source, corrupt ? stored : std::filesystem::path(), missing.what()));
  }
}

}  // namespace commpass::xdp
