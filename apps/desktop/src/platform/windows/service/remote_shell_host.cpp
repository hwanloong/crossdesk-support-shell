#include "remote_shell_host.h"

#include <vector>

namespace crossdesk {

namespace {
constexpr size_t kReadChunkBytes = 4096;
}

RemoteShellHost::~RemoteShellHost() { Close(); }

bool RemoteShellHost::Start(uint16_t cols, uint16_t rows, OutputFn on_output,
                            ExitFn on_exit) {
  std::lock_guard lock(mutex_);
  if (running_.load() || cols == 0 || rows == 0) return false;

  HANDLE input_read = nullptr, output_write = nullptr;
  HANDLE input_write = nullptr, output_read = nullptr;
  auto fail = [&]() {
    if (input_read) CloseHandle(input_read);
    if (output_write) CloseHandle(output_write);
    if (input_write) CloseHandle(input_write);
    if (output_read) CloseHandle(output_read);
    return false;
  };
  if (!CreatePipe(&input_read, &input_write, nullptr, 0)) return fail();
  if (!CreatePipe(&output_read, &output_write, nullptr, 0)) return fail();

  HPCON console = nullptr;
  const COORD size{static_cast<SHORT>(cols), static_cast<SHORT>(rows)};
  if (FAILED(CreatePseudoConsole(size, input_read, output_write, 0, &console)))
    return fail();
  // The pseudo console now owns these ends; close our copies.
  CloseHandle(input_read);
  CloseHandle(output_write);
  input_read = output_write = nullptr;

  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<char> attr_buffer(attr_size);
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buffer.data());
  if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
      !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                 console, sizeof(console), nullptr, nullptr)) {
    ClosePseudoConsole(console);
    CloseHandle(input_write);
    CloseHandle(output_read);
    return false;
  }

  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList = attrs;
  PROCESS_INFORMATION info{};
  // CreateProcessW may modify the command line buffer.
  std::wstring command_line = L"cmd.exe";
  const BOOL created = CreateProcessW(
      nullptr, command_line.data(), nullptr, nullptr, FALSE,
      EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
      &startup.StartupInfo, &info);
  DeleteProcThreadAttributeList(attrs);
  if (!created) {
    ClosePseudoConsole(console);
    CloseHandle(input_write);
    CloseHandle(output_read);
    return false;
  }

  console_ = console;
  input_write_ = input_write;
  output_read_ = output_read;
  process_ = info.hProcess;
  thread_ = info.hThread;
  on_output_ = std::move(on_output);
  on_exit_ = std::move(on_exit);
  running_.store(true);
  reader_ = std::thread([source = output_read_, cb = on_output_]() mutable {
    ReadLoop(source, std::move(cb));
  });
  waiter_ = std::thread([this] { WaitLoop(); });
  return true;
}

bool RemoteShellHost::Write(const std::string& bytes) {
  std::lock_guard lock(mutex_);
  if (!running_.load() || !input_write_ || bytes.empty()) return false;
  DWORD written = 0;
  return WriteFile(input_write_, bytes.data(), static_cast<DWORD>(bytes.size()),
                   &written, nullptr) != 0;
}

bool RemoteShellHost::Resize(uint16_t cols, uint16_t rows) {
  std::lock_guard lock(mutex_);
  if (!running_.load() || !console_ || cols == 0 || rows == 0) return false;
  const COORD size{static_cast<SHORT>(cols), static_cast<SHORT>(rows)};
  return SUCCEEDED(ResizePseudoConsole(console_, size));
}

// Teardown runs in every state, including after cmd.exe exited on its own.
// The reader thread only returns once the pseudo console closes its output
// pipe, so the console must be closed before the threads are joined.
void RemoteShellHost::Close() {
  std::thread reader, waiter;
  {
    std::lock_guard lock(mutex_);
    running_.store(false);
    if (process_) TerminateProcess(process_, 1);
    if (console_) {
      ClosePseudoConsole(console_);
      console_ = nullptr;
    }
    if (input_write_) {
      CloseHandle(input_write_);
      input_write_ = nullptr;
    }
    reader.swap(reader_);
    waiter.swap(waiter_);
  }
  // A callback may run on one of these threads and call Close(); joining
  // yourself would deadlock, so detach in that case.
  const auto self = std::this_thread::get_id();
  if (reader.joinable()) {
    if (reader.get_id() == self) reader.detach();
    else reader.join();
  }
  if (waiter.joinable()) {
    if (waiter.get_id() == self) waiter.detach();
    else waiter.join();
  }
  std::lock_guard lock(mutex_);
  if (output_read_) { CloseHandle(output_read_); output_read_ = nullptr; }
  if (thread_) { CloseHandle(thread_); thread_ = nullptr; }
  if (process_) { CloseHandle(process_); process_ = nullptr; }
}

// Reads the handle passed in at start: Close() may reset the member while this
// thread is still running, so the member must not be read here.
void RemoteShellHost::ReadLoop(HANDLE source, OutputFn on_output) {
  std::vector<char> buffer(kReadChunkBytes);
  while (true) {
    DWORD read = 0;
    if (!ReadFile(source, buffer.data(), static_cast<DWORD>(buffer.size()),
                  &read, nullptr) || read == 0)
      break;
    if (on_output) on_output(std::string(buffer.data(), read));
  }
}

void RemoteShellHost::WaitLoop() {
  HANDLE process = nullptr;
  {
    std::lock_guard lock(mutex_);
    process = process_;
  }
  if (!process) return;
  WaitForSingleObject(process, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process, &code);
  const bool was_running = running_.exchange(false);
  if (was_running && on_exit_) on_exit_(static_cast<int32_t>(code));
}

}  // namespace crossdesk
