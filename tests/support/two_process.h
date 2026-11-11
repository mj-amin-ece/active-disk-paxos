#pragma once

#include <chrono>
#include <csignal>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

/**
 * A second process for the tests that need two instances the way a cluster runs them, one Commpass per process. Two
 * instances also live in one process when each binds its own port:
 * `Unprivileged.TwoUdpInstancesInOneProcessExchangeAFrame` runs them so. The body runs in a fork; its exit code and
 * what it wrote come back to the parent.
 */
namespace test_support {

/**
 * The handle of a forked child: its pid and the read end of its pipe. Owning: a child still running when the handle
 * goes is killed and reaped. A test may leave its body early (the library threw, an assertion was fatal). It would
 * otherwise leave a replica with no bound alive for ever, holding ctest's pipe open through the whole timeout. A
 * child that `kill` or `wait_exit` reaped is forgotten (pid -1): its pid may be another process by then. Move-only,
 * as an owner of a process.
 */
struct Child {
  pid_t pid;
  int from_child;

  Child(pid_t child_pid, int fd) : pid(child_pid), from_child(fd) {}

  Child(const Child &) = delete;
  Child &operator=(const Child &) = delete;

  Child(Child &&other) noexcept : pid(other.pid), from_child(other.from_child) {
    other.pid = -1;
    other.from_child = -1;
  }

  Child &operator=(Child &&) = delete;

  ~Child() {
    if (pid > 0) {
      ::kill(pid, SIGKILL);
      int status = 0;
      (void) ::waitpid(pid, &status, 0);
    }
    if (from_child >= 0) {
      close(from_child);
    }
  }
};

/** A pipe whose two ends close with it, so the handshake pipes of a forking test leak no descriptor on an ASSERT
 * path. */
struct Pipe {
  int read_end = -1;
  int write_end = -1;

  Pipe() {
    int fds[2];
    if (pipe(fds) != 0) {
      throw std::runtime_error("two_process: pipe() failed");
    }
    read_end = fds[0];
    write_end = fds[1];
  }

  Pipe(const Pipe &) = delete;
  Pipe &operator=(const Pipe &) = delete;

  ~Pipe() {
    if (read_end >= 0) {
      close(read_end);
    }
    if (write_end >= 0) {
      close(write_end);
    }
  }
};

/** Fork; the child runs `body` and _exits with its return value. After an exception it exits with 3 and writes the
 * text of the exception. */
inline Child spawn(const std::function<int()> &body) {
  int fds[2];
  if (pipe(fds) != 0) {
    throw std::runtime_error("two_process: pipe() failed");
  }

  const pid_t pid = fork();
  if (pid < 0) {
    // Never hand back a pid of -1: waitpid(-1) adopts any child (a false pass) and kill(-1, SIGKILL) signals every
    // process the caller may signal.
    close(fds[0]);
    close(fds[1]);
    throw std::runtime_error("two_process: fork() failed");
  }

  // The child runs the body, reports an exception on the pipe and leaves without unwinding.
  if (pid == 0) {
    close(fds[0]);
    int code = 3;
    try {
      code = body();
    } catch (const std::exception &e) {
      const std::string what = std::string("child threw: ") + e.what() + "\n";
      // The result is checked, not cast away: write() is warn_unused_result, and a fortified release build (-O2,
      // _FORTIFY_SOURCE) refuses the (void) idiom.
      if (write(fds[1], what.data(), what.size()) < 0) {
        code = 3;  // nothing else to do: the parent's pipe is gone
      }
    }
    close(fds[1]);
    _exit(code);  // never run the parent's destructors or gtest's teardown here
  }

  close(fds[1]);
  return {pid, fds[0]};
}

/** The child killed outright (SIGKILL) and reaped: a replica that dies mid-run. */
inline void kill(Child &child) {
  ::kill(child.pid, SIGKILL);
  int status = 0;
  (void) ::waitpid(child.pid, &status, 0);
  child.pid = -1;
}

/** The child's exit code (128 + signal when killed); -1 after SIGKILL past the deadline. */
inline int wait_exit(Child &child, std::chrono::seconds deadline) {
  if (child.pid <= 0) {
    throw std::invalid_argument("two_process: not a child of this process");
  }

  const auto until = std::chrono::steady_clock::now() + deadline;
  int status = 0;
  while (std::chrono::steady_clock::now() < until) {
    const pid_t reaped = waitpid(child.pid, &status, WNOHANG);
    if (reaped == child.pid) {
      child.pid = -1;  // reaped: the handle's going signals nobody
      return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  // Past the deadline: the child is killed and reaped.
  ::kill(child.pid, SIGKILL);
  waitpid(child.pid, &status, 0);
  child.pid = -1;
  return -1;
}

/** Everything the child wrote on its pipe. Call it after `wait_exit`, which forgets the pid and leaves the pipe with
 * the handle. */
inline std::string drain(Child &child) {
  if (child.from_child < 0) {
    throw std::invalid_argument("two_process: not a child of this process");
  }

  std::string out;
  char buffer[256];
  for (ssize_t count = 0; (count = read(child.from_child, buffer, sizeof buffer)) > 0;) {
    out.append(buffer, static_cast<std::size_t>(count));
  }

  close(child.from_child);
  child.from_child = -1;
  return out;
}

}  // namespace test_support
