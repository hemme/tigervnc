/* This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 * 
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <winsock2.h>

#include <algorithm>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <string>
#include <stdexcept>

#include <FL/fl_utf8.h>

#include <core/LogWriter.h>
#include <core/i18n.h>
#include <core/string.h>

#include <network/TcpSocket.h>

#include "SshTunnel.h"

static core::LogWriter vlog("SshTunnel");

// ssh process of the current tunnel (nullptr once it has been found to have
// ended), and the file it writes its errors to: its console window closes
// too soon to read them there
static HANDLE tunnelProcess = nullptr;
static bool tunnelStarted = false;
static DWORD tunnelExitCode = 0;
static std::wstring tunnelLog;
static std::string tunnelTarget;
static int tunnelPort = 0;

static std::wstring toWide(const std::string& s)
{
  // No more wide characters are needed than there are bytes
  std::wstring w(s.size() + 1, L'\0');
  fl_utf8towc(s.c_str(), (unsigned)s.size() + 1, &w[0], (unsigned)w.size());
  w.resize(wcslen(w.c_str()));
  return w;
}

// The end of ssh's log, where it explains why it gave up
static std::string logTail()
{
  FILE* f = _wfopen(tunnelLog.c_str(), L"rb");
  if (f == nullptr)
    return std::string();

  // The last kilobyte is plenty
  char buffer[1024];
  fseek(f, -(long)sizeof(buffer), SEEK_END);
  size_t len = fread(buffer, 1, sizeof(buffer), f);
  fclose(f);

  std::string text(buffer, len);

  // The first line is probably cut in half
  if (len == sizeof(buffer)) {
    size_t nl = text.find('\n');
    text.erase(0, nl == std::string::npos ? 0 : nl + 1);
  }

  // The log may have Windows line endings
  text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
  while (!text.empty() && isspace((unsigned char)text.back()))
    text.pop_back();

  // It starts with ssh's version banner, which is of no interest here
  if (text.rfind("OpenSSH_", 0) == 0) {
    size_t nl = text.find('\n');
    text.erase(0, nl == std::string::npos ? text.size() : nl + 1);
  }

  return text;
}


int SshTunnel::establish(const char* username, const char* host,
                         int remotePort)
{
  if (running())
    return tunnelPort;

  // ssh is not restarted behind the user's back once it has failed, that
  // is what the reconnect prompt and shutdown() are for
  if (tunnelStarted) {
    std::string reason = failureReason();
    if (reason.empty())
      reason = core::format(_("The SSH tunnel to \"%s\" is no longer running"),
                            tunnelTarget.c_str());
    throw std::runtime_error(reason);
  }

  // ssh only binds the local port once it has logged in, so the connection
  // attempts are retried until it turns up (see mainloop())
  network::initSockets();
  tunnelPort = network::findFreeTcpPort();

  tunnelTarget = host;
  if ((username != nullptr) && (username[0] != '\0'))
    tunnelTarget = std::string(username) + "@" + host;

  wchar_t dir[MAX_PATH];
  wchar_t log[MAX_PATH];
  if ((GetTempPathW(MAX_PATH, dir) == 0) ||
      (GetTempFileNameW(dir, L"tnc", 0, log) == 0))
    throw std::runtime_error(_("Failed to create a log file for the SSH tunnel"));
  tunnelLog = log;

  // -E keeps ssh's error messages. ExitOnForwardFailure makes ssh quit,
  // rather than linger uselessly, if it cannot listen on the local port.
  std::wstring cmdline =
    L"ssh -N -o ExitOnForwardFailure=yes -L " +
    std::to_wstring(tunnelPort) + L":localhost:" +
    std::to_wstring(remotePort) + L" -E \"" + tunnelLog + L"\" " +
    toWide(tunnelTarget);
  std::wstring title = toWide(core::format(
    _("TigerVNC SSH tunnel to %s"), tunnelTarget.c_str()));

  STARTUPINFOW si;
  memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  si.lpTitle = const_cast<LPWSTR>(title.c_str());

  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof(pi));

  // A console of its own lets ssh ask for passwords and host keys
  if (!CreateProcessW(nullptr, &cmdline[0], nullptr, nullptr, FALSE,
                      CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi)) {
    DWORD err = GetLastError();

    DeleteFileW(tunnelLog.c_str());
    tunnelLog.clear();
    tunnelTarget.clear();

    if (err == ERROR_FILE_NOT_FOUND)
      throw std::runtime_error(
        _("No SSH client was found. Install one (e.g. OpenSSH) or make "
          "sure \"ssh\" is in the PATH."));

    throw std::runtime_error(
      core::format(_("Failed to start the SSH tunnel: CreateProcessW error %ld"),
                   (long)err));
  }

  CloseHandle(pi.hThread);
  tunnelProcess = pi.hProcess;
  tunnelStarted = true;

  vlog.info(_("Started SSH tunnel to \"%s\" on local port %d"),
            tunnelTarget.c_str(), tunnelPort);

  return tunnelPort;
}


bool SshTunnel::running()
{
  if (tunnelProcess == nullptr)
    return false;

  if (WaitForSingleObject(tunnelProcess, 0) != WAIT_OBJECT_0)
    return true;

  GetExitCodeProcess(tunnelProcess, &tunnelExitCode);
  CloseHandle(tunnelProcess);
  tunnelProcess = nullptr;

  vlog.info(_("The SSH tunnel to \"%s\" has ended, ssh exited with status %lu"),
            tunnelTarget.c_str(), (unsigned long)tunnelExitCode);

  return false;
}


std::string SshTunnel::failureReason()
{
  // ssh exits with 255 when it has given up; anything else means it was
  // closed, and then the connection's own error is the better explanation
  if (running() || !tunnelStarted || (tunnelExitCode != 255))
    return std::string();

  std::string tail = logTail();
  if (tail.empty())
    return core::format(_("The SSH tunnel to \"%s\" failed"),
                        tunnelTarget.c_str());

  return core::format(_("The SSH tunnel to \"%s\" failed:\n\n%s"),
                      tunnelTarget.c_str(), tail.c_str());
}


void SshTunnel::shutdown()
{
  if (running()) {
    // ssh cannot be asked to quit, so it is terminated instead. Wait for
    // it to let go of its log file.
    TerminateProcess(tunnelProcess, 0);
    WaitForSingleObject(tunnelProcess, 2000);
  }

  // running() has already closed the handle if ssh had ended by itself
  if (tunnelProcess != nullptr) {
    CloseHandle(tunnelProcess);
    tunnelProcess = nullptr;
  }

  if (!tunnelLog.empty()) {
    if (!DeleteFileW(tunnelLog.c_str()) && (GetLastError() != ERROR_FILE_NOT_FOUND))
      vlog.error(_("Failed to remove the SSH tunnel log \"%ls\": error %ld"),
                 tunnelLog.c_str(), (long)GetLastError());
    tunnelLog.clear();
  }

  tunnelStarted = false;
  tunnelTarget.clear();
}
