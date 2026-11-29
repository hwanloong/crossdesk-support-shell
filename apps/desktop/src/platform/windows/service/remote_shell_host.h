/*
 * Host side of the remote command shell. Runs cmd.exe in a pseudo console
 * (ConPTY) so interactive programs and colors work over the "shell" stream.
 * Windows only.
 */

#ifndef _REMOTE_SHELL_HOST_H_
#define _REMOTE_SHELL_HOST_H_

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace crossdesk {

class RemoteShellHost {
 public:
  // Called with raw console bytes (UTF-8 or the console code page).
  using OutputFn = std::function<void(const std::string& bytes)>;
  // Called when the shell process exits. exit_code comes from cmd.exe.
  using ExitFn = std::function<void(int32_t exit_code)>;

  RemoteShellHost() = default;
  ~RemoteShellHost();
  RemoteShellHost(const RemoteShellHost&) = delete;
  RemoteShellHost& operator=(const RemoteShellHost&) = delete;

  // Starts cmd.exe in a new pseudo console. Returns false on failure.
  bool Start(uint16_t cols, uint16_t rows, OutputFn on_output, ExitFn on_exit);
  bool Write(const std::string& bytes);
  bool Resize(uint16_t cols, uint16_t rows);
  // Ends the process and releases the pseudo console. Safe to call repeatedly.
  void Close();
  bool Running() const { return running_.load(); }

 private:
  static void ReadLoop(HANDLE source, OutputFn on_output);
  void WaitLoop();

  std::mutex mutex_;
  HPCON console_ = nullptr;
  HANDLE input_write_ = nullptr;
  HANDLE output_read_ = nullptr;
  HANDLE process_ = nullptr;
  HANDLE thread_ = nullptr;
  std::thread reader_;
  std::thread waiter_;
  std::atomic<bool> running_{false};
  OutputFn on_output_;
  ExitFn on_exit_;
};

}  // namespace crossdesk

#endif
