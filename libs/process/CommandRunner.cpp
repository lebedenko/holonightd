// SPDX-License-Identifier: GPL-3.0-or-later
// holonightd - Lightweight daemon for routine maintenance automation.
// Copyright (C) 2026 holonightd contributors
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "holonightd/CommandRunner.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace holonightd {

namespace {

constexpr int kCommandFailedToStart = 127;
constexpr int kCommandTimedOut = 124;
constexpr int kCommandCancelled = 125;
constexpr auto kTerminationGracePeriod = std::chrono::milliseconds{250};

constexpr int kPollIntervalMs = 10;

class PipeEnd {
 public:
  explicit PipeEnd(int descriptor) : fd_{descriptor} {}
  PipeEnd(const PipeEnd&) = delete;
  PipeEnd& operator=(const PipeEnd&) = delete;
  PipeEnd(PipeEnd&&) = delete;
  PipeEnd& operator=(PipeEnd&&) = delete;
  ~PipeEnd() { reset(); }

  void reset() {
    if (fd_ >= 0) {
      close(std::exchange(fd_, -1));
    }
  }
  [[nodiscard]] int get() const { return fd_; }

 private:
  int fd_;
};

class Child {
 public:
  explicit Child(pid_t pid) : pid_{pid} {}
  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;
  Child(Child&&) = delete;
  Child& operator=(Child&&) = delete;
  ~Child() {
    if (!finished_) {
      kill(-pid_, SIGKILL);
      kill(pid_, SIGKILL);
      while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
      }
    }
  }

  void reap(int flags) {
    if (finished_) {
      return;
    }
    pid_t result = waitpid(pid_, &status_, flags);
    while (result < 0 && errno == EINTR) {
      result = waitpid(pid_, &status_, flags);
    }
    if (result < 0) {
      finished_ = errno == ECHILD;
      throw std::runtime_error("Failed to wait for command: " + std::string(std::strerror(errno)));
    }
    finished_ = result == pid_;
  }
  [[nodiscard]] bool finished() const { return finished_; }
  [[nodiscard]] int status() const { return status_; }

 private:
  pid_t pid_;
  int status_{};
  bool finished_{false};
};

void appendBounded(std::string& output, const char* data, std::size_t size, std::size_t limit, bool& truncated) {
  const auto remaining = output.size() < limit ? limit - output.size() : 0;
  const auto accepted = std::min(size, remaining);
  output.append(data, accepted);
  truncated = truncated || accepted < size;
}

int normalizedExitCode(int status) {
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return kCommandFailedToStart;
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
CommandResult CommandRunner::run(const std::string& command, CommandOptions options) {
  std::array<char, 4096> buffer{};
  CommandResult result;
  result.command = command;
  std::array<char, 3> shell_name{'s', 'h', '\0'};
  std::array<char, 3> command_flag{'-', 'c', '\0'};
  std::vector<char> command_text(command.begin(), command.end());
  command_text.push_back('\0');
  std::array<char*, 4> shell_args{shell_name.data(), command_flag.data(), command_text.data(), nullptr};
  std::array<int, 2> pipe_fds{};
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
  if (pipe2(pipe_fds.data(), O_CLOEXEC) != 0) {
    throw std::runtime_error{"failed to create command pipe: " + std::string(std::strerror(errno))};
  }
  PipeEnd reader{pipe_fds[0]};
  PipeEnd writer{pipe_fds[1]};
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int flags = fcntl(reader.get(), F_GETFL);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  if (flags < 0 || fcntl(reader.get(), F_SETFL, flags | O_NONBLOCK) < 0) {
    throw std::runtime_error{"failed to configure command pipe: " + std::string(std::strerror(errno))};
  }

  const pid_t child_pid = fork();
  if (child_pid < 0) {
    throw std::runtime_error{"failed to fork command: " + std::string(std::strerror(errno))};
  }
  if (child_pid == 0) {
    reader.reset();
    if (setpgid(0, 0) < 0 || dup2(writer.get(), STDOUT_FILENO) < 0 || dup2(writer.get(), STDERR_FILENO) < 0) {
      _exit(kCommandFailedToStart);
    }
    if (writer.get() != STDOUT_FILENO && writer.get() != STDERR_FILENO) {
      writer.reset();
    }
    execv("/bin/sh", shell_args.data());
    _exit(kCommandFailedToStart);
  }

  Child child{child_pid};
  writer.reset();
  // EACCES means the child has already exec'd after establishing its group.
  if (setpgid(child_pid, child_pid) < 0 && errno != EACCES && errno != ESRCH) {
    throw std::runtime_error{"failed to establish command group: " + std::string(std::strerror(errno))};
  }

  const auto deadline = std::chrono::steady_clock::now() + options.timeout;
  while (!child.finished() || reader.get() >= 0) {
    if (reader.get() >= 0) {
      const auto bytes_read = read(reader.get(), buffer.data(), buffer.size());
      if (bytes_read > 0) {
        appendBounded(result.output, buffer.data(), static_cast<std::size_t>(bytes_read), options.max_output_bytes,
                      result.output_truncated);
      } else if (bytes_read == 0) {
        reader.reset();
      } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        throw std::runtime_error("Failed to read command pipe: " + std::string(std::strerror(errno)));
      }
    }
    child.reap(WNOHANG);
    if (child.finished() && reader.get() < 0) {
      break;
    }

    const bool cancelled = options.stop_requested != nullptr && options.stop_requested->load(std::memory_order_relaxed);
    if (cancelled || std::chrono::steady_clock::now() >= deadline) {
      result.cancelled = cancelled;
      result.timed_out = !cancelled;
      kill(-child_pid, SIGTERM);
      const auto grace_deadline = std::chrono::steady_clock::now() + kTerminationGracePeriod;
      while (std::chrono::steady_clock::now() < grace_deadline) {
        child.reap(WNOHANG);
        if (child.finished() && kill(-child_pid, 0) < 0 && errno == ESRCH) {
          break;
        }
        poll(nullptr, 0, kPollIntervalMs);
      }
      kill(-child_pid, SIGKILL);
      if (reader.get() >= 0) {
        result.output_truncated = true;
        reader.reset();
      }
      child.reap(0);
      break;
    }

    pollfd descriptor{.fd = reader.get(), .events = POLLIN, .revents = 0};
    (void)poll(&descriptor, 1, kPollIntervalMs);
  }

  result.exit_code = normalizedExitCode(child.status());
  if (result.timed_out) {
    result.exit_code = kCommandTimedOut;
  }
  if (result.cancelled) {
    result.exit_code = kCommandCancelled;
  }
  return result;
}

}  // namespace holonightd
