/*
 * Host-side remote command shell. Only a Windows host can run it; other
 * platforms refuse every request. A local user must approve each start.
 */

#include <remote_action.h>
#include <stream_names.h>

#include <cstring>
#include <string>

#include "rd_log.h"
#include "localization.h"
#include "runtime/gui_runtime.h"

#if _WIN32
#include <windows.h>
#endif

namespace crossdesk {

namespace {
#if _WIN32
// Confirmation is a plain modal box, the same approach used for other
// host-side prompts in this app.
bool ConfirmRemoteShell(const std::string& remote_id) {
  const std::wstring text =
      L"远程控制端 " + std::wstring(remote_id.begin(), remote_id.end()) +
      L" 请求打开本机命令行 (cmd.exe)。\n\n"
      L"对方将可以在本机以当前用户身份执行命令。是否允许？";
  return MessageBoxW(nullptr, text.c_str(), L"CrossDesk - 远程命令行",
                     MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST) ==
         IDYES;
}
#endif

void SendShellStatus(GuiRuntime& runtime, const std::string& remote_id,
                     uint32_t session, ShellStatus status, int32_t exit_code) {
  RemoteAction reply{};
  reply.type = ControlType::shell;
  reply.sh.op = ShellOp::status;
  reply.sh.status = status;
  reply.sh.session_id = session;
  reply.sh.exit_code = exit_code;
  const auto json = RemoteAction::ToJson(reply);
  runtime.SendControllerData(remote_id, json.data(), json.size(), kShellStream);
}
}  // namespace

void GuiRuntime::CloseRemoteShell(const std::string& reason) {
#if _WIN32
  std::unique_ptr<RemoteShellHost> host;
  std::string owner;
  uint32_t session = 0;
  {
    std::lock_guard lock(shell_mutex_);
    host = std::move(remote_shell_);
    owner = shell_owner_;
    session = shell_session_;
    shell_owner_.clear();
    shell_pending_consent_ = false;
  }
  if (host) host->Close();
  if (!owner.empty())
    SendShellStatus(*this, owner, session, ShellStatus::exited, -1);
  if (!reason.empty()) LOG_INFO("Remote shell closed: {}", reason);
#else
  (void)reason;
#endif
}

void GuiRuntime::HandleShellAction(const std::string& remote_id,
                                   const RemoteAction& action) {
#if _WIN32
  if (!IsAuthorizedController(remote_id)) return;
  const auto& sh = action.sh;

  if (sh.op == ShellOp::start) {
    {
      std::lock_guard lock(shell_mutex_);
      if (shell_pending_consent_ || (remote_shell_ && remote_shell_->Running())) {
        SendShellStatus(*this, remote_id, sh.session_id, ShellStatus::denied, 0);
        return;
      }
      shell_pending_consent_ = true;
    }
    // The prompt blocks this thread until the local user answers.
    const bool approved = ConfirmRemoteShell(remote_id);
    std::lock_guard lock(shell_mutex_);
    shell_pending_consent_ = false;
    if (!approved) {
      SendShellStatus(*this, remote_id, sh.session_id, ShellStatus::denied, 0);
      return;
    }
    auto host = std::make_unique<RemoteShellHost>();
    const std::string owner = remote_id;
    const uint32_t session = sh.session_id;
    const bool started = host->Start(
        sh.cols, sh.rows,
        [this, owner, session](const std::string& bytes) {
          RemoteAction out{};
          out.type = ControlType::shell;
          out.sh.op = ShellOp::output;
          out.sh.session_id = session;
          out.text = bytes;
          const auto json = RemoteAction::ToJson(out);
          SendControllerData(owner, json.data(), json.size(), kShellStream);
        },
        [this, owner, session](int32_t exit_code) {
          SendShellStatus(*this, owner, session, ShellStatus::exited, exit_code);
          std::lock_guard exit_lock(shell_mutex_);
          if (shell_owner_ == owner) shell_owner_.clear();
        });
    if (!started) {
      SendShellStatus(*this, remote_id, sh.session_id, ShellStatus::failed, 0);
      return;
    }
    remote_shell_ = std::move(host);
    shell_owner_ = remote_id;
    shell_session_ = sh.session_id;
    SendShellStatus(*this, remote_id, sh.session_id, ShellStatus::running, 0);
    return;
  }

  // Every other operation must come from the controller that owns the shell.
  {
    std::lock_guard lock(shell_mutex_);
    if (shell_owner_ != remote_id || shell_session_ != sh.session_id) return;
  }
  if (sh.op == ShellOp::input) {
    std::lock_guard lock(shell_mutex_);
    if (remote_shell_) remote_shell_->Write(action.text);
  } else if (sh.op == ShellOp::resize) {
    std::lock_guard lock(shell_mutex_);
    if (remote_shell_) remote_shell_->Resize(sh.cols, sh.rows);
  } else if (sh.op == ShellOp::close) {
    CloseRemoteShell("closed by controller");
  }
#else
  (void)action;
  SendShellStatus(*this, remote_id, action.sh.session_id, ShellStatus::denied, 0);
#endif
}

}  // namespace crossdesk
