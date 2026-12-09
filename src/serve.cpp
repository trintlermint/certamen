#include "serve.hpp"

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

#if defined(_WIN32)
  #ifndef _WIN32_WINNT
  #define _WIN32_WINNT 0x0A00
  #endif
  #ifndef NTDDI_VERSION
  #define NTDDI_VERSION 0x0A000006   // NTDDI_WIN10_RS5. ConPTY needs this version.
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
  #define NOMINMAX
  #endif
  #include <winsock2.h>   // winsock2.h before windows.h
  #include <windows.h>
  #include <io.h>
#endif

#include <libssh/libssh.h>
#include <libssh/server.h>
#include <libssh/callbacks.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
  #include <sys/ioctl.h>
  #include <sys/wait.h>
  #include <unistd.h>
  #include <poll.h>
  #include <fcntl.h>
  #include <errno.h>
  #if defined(__linux__)
    #include <pty.h>
  #elif defined(__APPLE__)
    #include <util.h>           // openpty
    #include <mach-o/dyld.h>    // _NSGetExecutablePath
  #endif
#endif

static volatile sig_atomic_t g_running = 1;

#if !defined(_WIN32)
static void sighandler(int) { g_running = 0; }
#endif

static std::string timestamp()
{
    auto now = std::chrono::system_clock::now();
    auto t = std::chrono::system_clock::to_time_t(now);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    return buf;
}

static void log_info(const std::string& msg)
{
    std::cout << "[" << timestamp() << "] " << msg << "\n" << std::flush;
}

static void log_err(const std::string& msg)
{
    std::cerr << "[" << timestamp() << "] ERRO: " << msg << "\n" << std::flush;
}

static std::string current_executable_path()
{
#if defined(_WIN32)
    std::wstring buf(MAX_PATH, L'\0');
    for (;;)
    {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return "certamen.exe";
        if (n < buf.size()) { buf.resize(n); break; }
        buf.resize(buf.size() * 2);
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, buf.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(len > 0 ? len - 1 : 0, '\0');
    if (len > 0)
        WideCharToMultiByte(CP_UTF8, 0, buf.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
#elif defined(__APPLE__)
    uint32_t sz = 0;
    _NSGetExecutablePath(nullptr, &sz);
    std::string buf(sz, '\0');
    if (_NSGetExecutablePath(buf.data(), &sz) != 0) return "certamen";
    buf.resize(std::strlen(buf.c_str()));
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(buf, ec);
    return ec ? buf : canonical.string();
#else
    return std::filesystem::read_symlink("/proc/self/exe").string();
#endif
}

static std::string create_metrics_file()
{
#if defined(_WIN32)
    wchar_t dir[MAX_PATH];
    DWORD dn = GetTempPathW(MAX_PATH, dir);
    if (dn == 0 || dn > MAX_PATH) return "";
    wchar_t file[MAX_PATH];
    if (GetTempFileNameW(dir, L"cert", 0, file) == 0) return "";
    int len = WideCharToMultiByte(CP_UTF8, 0, file, -1, nullptr, 0, nullptr, nullptr);
    std::string out(len > 0 ? len - 1 : 0, '\0');
    if (len > 0)
        WideCharToMultiByte(CP_UTF8, 0, file, -1, out.data(), len, nullptr, nullptr);
    return out;
#else
    char tmpl[] = "/tmp/certamen_metrics_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd >= 0) close(fd);
    return std::string(tmpl);
#endif
}

static bool ensure_host_key(const std::string& path)
{
    if (std::filesystem::exists(path)) return true;

    log_info("Generating host key: " + path);
    ssh_key key = nullptr;
    int rc = ssh_pki_generate(SSH_KEYTYPE_RSA, 2048, &key);
    if (rc != SSH_OK || key == nullptr)
    {
        log_err("Failed to generate RSA key.");
        return false;
    }
    rc = ssh_pki_export_privkey_file(key, nullptr, nullptr, nullptr, path.c_str());
    ssh_key_free(key);
    if (rc != SSH_OK)
    {
        log_err("Failed to write key to " + path);
        return false;
    }
    std::filesystem::permissions(path,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace);
    return true;
}

#if !defined(_WIN32)

static void bridge_io(ssh_channel channel, int master_fd, ssh_session session)
{
    char buf[8192];
    int ssh_fd = ssh_get_fd(session);
    if (ssh_fd < 0) return;

    // master descriptor is non-blocking
    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);

    while (ssh_channel_is_open(channel) && !ssh_channel_is_eof(channel))
    {
        struct pollfd fds[2];
        fds[0].fd = ssh_fd;
        fds[0].events = POLLIN;
        fds[1].fd = master_fd;
        fds[1].events = POLLIN;

        int ret = poll(fds, 2, 200);
        if (ret < 0)
        {
            if (errno == EINTR) continue;
            break;
        }

        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR))
        {
            ssh_execute_message_callbacks(session);

            while (true)
            {
                int n = ssh_channel_read_nonblocking(channel, buf, sizeof(buf), 0);
                if (n > 0)
                {
                    ssize_t off = 0;
                    while (off < n)
                    {
                        ssize_t w = write(master_fd, buf + off, static_cast<size_t>(n - off));
                        if (w < 0)
                        {
                            if (errno == EAGAIN || errno == EINTR) continue;
                            goto done;
                        }
                        off += w;
                    }
                }
                else if (n == SSH_ERROR)
                {
                    goto done;
                }
                else
                {
                    break;
                }
            }

            if (ssh_channel_is_eof(channel)) break;
        }

        if (fds[1].revents & POLLIN)
        {
            while (true)
            {
                ssize_t n = read(master_fd, buf, sizeof(buf));
                if (n > 0)
                {
                    int w = ssh_channel_write(channel, buf, static_cast<uint32_t>(n));
                    if (w == SSH_ERROR) goto done;
                }
                else if (n < 0 && (errno == EAGAIN || errno == EINTR))
                {
                    break;
                }
                else
                {
                    break;
                }
            }
        }
        // stop
        if (fds[1].revents & (POLLHUP | POLLERR))
        {
            while (true)
            {
                ssize_t n = read(master_fd, buf, sizeof(buf));
                if (n > 0)
                    ssh_channel_write(channel, buf, static_cast<uint32_t>(n));
                else
                    break;
            }
            break;
        }
    }

done:
    return;
}

static int message_callback(ssh_session, ssh_message msg, void* userdata)
{
    int master_fd = *static_cast<int*>(userdata);

    if (ssh_message_type(msg) == SSH_REQUEST_CHANNEL &&
        ssh_message_subtype(msg) == SSH_CHANNEL_REQUEST_WINDOW_CHANGE)
    {
        int cols = ssh_message_channel_request_pty_width(msg);
        int rows = ssh_message_channel_request_pty_height(msg);
        struct winsize ws{};
        ws.ws_col = static_cast<unsigned short>(cols);
        ws.ws_row = static_cast<unsigned short>(rows);
        ioctl(master_fd, TIOCSWINSZ, &ws);
        ssh_message_channel_request_reply_success(msg);
        return 0;
    }

    return 1;
}

static void run_pty_session(ssh_session session, ssh_channel channel,
                            int term_cols, int term_rows,
                            const std::string& term_type,
                            const std::string& self_path,
                            const std::string& metrics_path,
                            const std::vector<std::string>& quiz_files,
                            const std::string& client_user)
{
    struct winsize ws{};
    ws.ws_col = static_cast<unsigned short>(term_cols);
    ws.ws_row = static_cast<unsigned short>(term_rows);

    int master_fd = -1;
    pid_t child = forkpty(&master_fd, nullptr, nullptr, &ws);

    if (child < 0)
    {
        log_err("forkpty failed: " + std::string(strerror(errno)));
        return;
    }

    if (child == 0)
    {
        setenv("TERM", term_type.c_str(), 1);

        std::vector<std::string> args;
        args.push_back(self_path);
        args.push_back("--session");
        args.push_back("--metrics");
        args.push_back(metrics_path);
        for (const auto& f : quiz_files) args.push_back(f);

        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);

        execvp(argv[0], argv.data());
        perror("execvp");
        _exit(1);
    }

    log_info("Session started: user=" + client_user + " pid=" + std::to_string(child));
    ssh_set_message_callback(session, message_callback, &master_fd);
    bridge_io(channel, master_fd, session);
    close(master_fd);

    int status = 0;
    waitpid(child, &status, 0);

    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    log_info("Session ended: user=" + client_user + " pid=" + std::to_string(child) +
             " exit=" + std::to_string(exit_code));
}

#else   // _WIN32

static std::wstring widen(const std::string& s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// Quote one argument for CreateProcessW, and follow the CommandLineToArgvW rules.
static std::wstring quote_arg(const std::string& s8)
{
    std::wstring s = widen(s8);
    if (!s.empty() && s.find_first_of(L" \t\"") == std::wstring::npos)
        return s;

    std::wstring r = L"\"";
    size_t i = 0;
    while (i < s.size())
    {
        unsigned backslashes = 0;
        while (i < s.size() && s[i] == L'\\') { ++i; ++backslashes; }
        if (i == s.size())
        {
            r.append(static_cast<size_t>(backslashes) * 2, L'\\');
            break;
        }
        if (s[i] == L'"')
        {
            r.append(static_cast<size_t>(backslashes) * 2 + 1, L'\\');
            r.push_back(L'"');
            ++i;
        }
        else
        {
            r.append(backslashes, L'\\');
            r.push_back(s[i]);
            ++i;
        }
    }
    r.push_back(L'"');
    return r;
}

static std::wstring build_child_env(const std::string& term_type)
{
    auto is_term_entry = [](const wchar_t* e) {
        const wchar_t* key = L"TERM=";
        for (int i = 0; i < 5; ++i)
        {
            wchar_t c = e[i];
            if (!c) return false;
            if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - 32);
            if (c != key[i]) return false;
        }
        return true;
    };

    std::wstring block;
    LPWCH parent = GetEnvironmentStringsW();
    if (parent)
    {
        for (LPWCH p = parent; *p; )
        {
            size_t len = wcslen(p);
            if (!is_term_entry(p))
            {
                block.append(p, len);
                block.push_back(L'\0');
            }
            p += len + 1;
        }
        FreeEnvironmentStringsW(parent);
    }
    block += L"TERM=";
    block += widen(term_type.empty() ? "xterm-256color" : term_type);
    block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

static int message_callback(ssh_session, ssh_message msg, void* userdata)
{
    HPCON hpc = *static_cast<HPCON*>(userdata);

    if (ssh_message_type(msg) == SSH_REQUEST_CHANNEL &&
        ssh_message_subtype(msg) == SSH_CHANNEL_REQUEST_WINDOW_CHANGE)
    {
        int cols = ssh_message_channel_request_pty_width(msg);
        int rows = ssh_message_channel_request_pty_height(msg);
        COORD sz;
        sz.X = static_cast<SHORT>(cols);
        sz.Y = static_cast<SHORT>(rows);
        if (hpc) ResizePseudoConsole(hpc, sz);
        ssh_message_channel_request_reply_success(msg);
        return 0;
    }

    return 1;
}

static void run_pty_session(ssh_session session, ssh_channel channel,
                            int term_cols, int term_rows,
                            const std::string& term_type,
                            const std::string& self_path,
                            const std::string& metrics_path,
                            const std::vector<std::string>& quiz_files,
                            const std::string& client_user)
{
    HANDLE in_read = nullptr, in_write = nullptr;    // in_write: server to child input.
    HANDLE out_read = nullptr, out_write = nullptr;  // out_read: child output to server.

    if (!CreatePipe(&in_read, &in_write, nullptr, 0) ||
        !CreatePipe(&out_read, &out_write, nullptr, 0))
    {
        log_err("CreatePipe failed.");
        if (in_read)   CloseHandle(in_read);
        if (in_write)  CloseHandle(in_write);
        if (out_read)  CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        return;
    }

    COORD size;
    size.X = static_cast<SHORT>(term_cols);
    size.Y = static_cast<SHORT>(term_rows);

    HPCON hpc = nullptr;
    HRESULT hr = CreatePseudoConsole(size, in_read, out_write, 0, &hpc);
    // close the local copies.
    CloseHandle(in_read);
    CloseHandle(out_write);
    if (FAILED(hr))
    {
        log_err("CreatePseudoConsole failed: " + std::to_string(static_cast<long>(hr)));
        CloseHandle(in_write);
        CloseHandle(out_read);
        return;
    }

    STARTUPINFOEXW si;
    ZeroMemory(&si, sizeof(si));
    si.StartupInfo.cb = sizeof(STARTUPINFOEXW);

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
        HeapAlloc(GetProcessHeap(), 0, attr_size));

    bool attr_inited = si.lpAttributeList &&
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size);
    bool attr_ready = attr_inited &&
        UpdateProcThreadAttribute(si.lpAttributeList, 0,
            PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr, nullptr);

    if (!attr_ready)
    {
        log_err("Process attribute setup failed.");
        if (attr_inited) DeleteProcThreadAttributeList(si.lpAttributeList);
        if (si.lpAttributeList) HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        ClosePseudoConsole(hpc);
        CloseHandle(in_write);
        CloseHandle(out_read);
        return;
    }

    std::wstring cmd = quote_arg(self_path) + L" --session --metrics " + quote_arg(metrics_path);
    for (const auto& f : quiz_files) cmd += L" " + quote_arg(f);
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');

    std::wstring env = build_child_env(term_type);

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    BOOL ok = CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, FALSE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
        env.data(), nullptr, &si.StartupInfo, &pi);

    if (!ok)
    {
        log_err("CreateProcess failed: " + std::to_string(GetLastError()));
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        ClosePseudoConsole(hpc);
        CloseHandle(in_write);
        CloseHandle(out_read);
        return;
    }

    log_info("Session started: user=" + client_user + " pid=" + std::to_string(pi.dwProcessId));
    ssh_set_message_callback(session, message_callback, &hpc);
    // PeekNamedPipe watches console output, with libssh calls on this thread
    char buf[8192];
    socket_t ssh_fd = ssh_get_fd(session);

    while (ssh_channel_is_open(channel) && !ssh_channel_is_eof(channel))
    {
        bool child_exited = (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0);

        // Flush console out first
        bool io_error = false;
        DWORD avail = 0;
        while (PeekNamedPipe(out_read, nullptr, 0, nullptr, &avail, nullptr) && avail > 0)
        {
            DWORD to_read = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
            DWORD got = 0;
            if (!ReadFile(out_read, buf, to_read, &got, nullptr) || got == 0) { io_error = true; break; }
            if (ssh_channel_write(channel, buf, got) == SSH_ERROR) { io_error = true; break; }
        }
        if (io_error || child_exited) break;

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ssh_fd, &rfds);
        timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 50 * 1000;
        int sret = select(0, &rfds, nullptr, nullptr, &tv);  // Windows ignores nfds.
        if (sret == SOCKET_ERROR) break;

        if (sret > 0 && FD_ISSET(ssh_fd, &rfds))
        {
            ssh_execute_message_callbacks(session);

            // write one block per pass.
            int n = ssh_channel_read_nonblocking(channel, buf, sizeof(buf), 0);
            if (n > 0)
            {
                DWORD off = 0;
                while (off < static_cast<DWORD>(n))
                {
                    DWORD w = 0;
                    if (!WriteFile(in_write, buf + off, static_cast<DWORD>(n) - off, &w, nullptr))
                    {
                        io_error = true;
                        break;
                    }
                    off += w;
                }
            }
            else if (n == SSH_ERROR)
            {
                break;
            }
            if (io_error || ssh_channel_is_eof(channel)) break;
        }
    }

    ssh_set_message_callback(session, nullptr, nullptr);
    CloseHandle(in_write);
    // close input, then pconsole.
    ClosePseudoConsole(hpc);

    DWORD wait_rc = WaitForSingleObject(pi.hProcess, 5000);
    DWORD code = 1;
    if (wait_rc == WAIT_OBJECT_0)
    {
        if (!GetExitCodeProcess(pi.hProcess, &code)) code = static_cast<DWORD>(-1);
    }
    else
    {
        TerminateProcess(pi.hProcess, 1);
    }

    CloseHandle(out_read);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);

    log_info("Session ended: user=" + client_user + " pid=" + std::to_string(pi.dwProcessId) +
             " exit=" + std::to_string(static_cast<int>(code)));
}

#endif  // _WIN32

static void handle_client(ssh_session session,
                          const std::string& password,
                          const std::vector<std::string>& quiz_files,
                          const std::string& self_path)
{
    log_info("Starting key exchange...");
    if (ssh_handle_key_exchange(session) != SSH_OK)
    {
        log_err(std::string("Key exchange failed: ") + ssh_get_error(session));
        return;
    }
    log_info("Key exchange complete.");

    bool authenticated = false;
    std::string client_user;
    for (int attempts = 0; attempts < 20 && !authenticated; ++attempts)
    {
        ssh_message msg = ssh_message_get(session);
        if (!msg) break;

        if (ssh_message_type(msg) == SSH_REQUEST_AUTH)
        {
            int subtype = ssh_message_subtype(msg);
            const char* user = ssh_message_auth_user(msg);
            if (user) client_user = user;

            if (subtype == SSH_AUTH_METHOD_PASSWORD)
            {
                const char* pw = ssh_message_auth_password(msg);
                if (password.empty() || (pw && password == pw))
                {
                    ssh_message_auth_reply_success(msg, 0);
                    authenticated = true;
                    log_info("Authenticated: " + client_user + " (password)");
                }
                else
                {
                    log_info("Authentication rejected: wrong password from " + client_user);
                    ssh_message_auth_set_methods(msg, SSH_AUTH_METHOD_PASSWORD);
                    ssh_message_reply_default(msg);
                }
            }
            else if (subtype == SSH_AUTH_METHOD_NONE)
            {
                if (password.empty())
                {
                    ssh_message_auth_reply_success(msg, 0);
                    authenticated = true;
                    log_info("Authenticated: " + client_user + " (none)");
                }
                else
                {
                    ssh_message_auth_set_methods(msg, SSH_AUTH_METHOD_PASSWORD);
                    ssh_message_reply_default(msg);
                }
            }
            else
            {
                if (!password.empty())
                    ssh_message_auth_set_methods(msg, SSH_AUTH_METHOD_PASSWORD);
                else
                    ssh_message_auth_set_methods(msg, SSH_AUTH_METHOD_NONE);
                ssh_message_reply_default(msg);
            }
        }
        else
        {
            ssh_message_reply_default(msg);
        }
        ssh_message_free(msg);
    }

    if (!authenticated)
    {
        log_err("Authentication failed: " + client_user);
        return;
    }

    ssh_channel channel = nullptr;
    for (int i = 0; i < 30 && !channel; ++i)
    {
        ssh_message msg = ssh_message_get(session);
        if (!msg) break;

        if (ssh_message_type(msg) == SSH_REQUEST_CHANNEL_OPEN &&
            ssh_message_subtype(msg) == SSH_CHANNEL_SESSION)
        {
            channel = ssh_message_channel_request_open_reply_accept(msg);
            log_info("Channel opened for " + client_user);
        }
        else
        {
            ssh_message_reply_default(msg);
        }
        ssh_message_free(msg);
    }

    if (!channel)
    {
        log_err("No channel from " + client_user);
        return;
    }

    bool got_pty = false;
    bool got_shell = false;
    int term_cols = 80, term_rows = 24;
    std::string term_type = "xterm-256color";

    for (int i = 0; i < 30 && !(got_pty && got_shell); ++i)
    {
        ssh_message msg = ssh_message_get(session);
        if (!msg) break;

        if (ssh_message_type(msg) == SSH_REQUEST_CHANNEL)
        {
            int sub = ssh_message_subtype(msg);
            if (sub == SSH_CHANNEL_REQUEST_PTY)
            {
                term_cols = ssh_message_channel_request_pty_width(msg);
                term_rows = ssh_message_channel_request_pty_height(msg);
                const char* t = ssh_message_channel_request_pty_term(msg);
                if (t && t[0]) term_type = t;
                ssh_message_channel_request_reply_success(msg);
                got_pty = true;
                log_info("PTY: " + std::to_string(term_cols) + "x" +
                    std::to_string(term_rows) + " term=" + term_type +
                    " user=" + client_user);
            }
            else if (sub == SSH_CHANNEL_REQUEST_SHELL)
            {
                ssh_message_channel_request_reply_success(msg);
                got_shell = true;
            }
            else if (sub == SSH_CHANNEL_REQUEST_WINDOW_CHANGE)
            {
                term_cols = ssh_message_channel_request_pty_width(msg);
                term_rows = ssh_message_channel_request_pty_height(msg);
                ssh_message_channel_request_reply_success(msg);
            }
            else
            {
                ssh_message_reply_default(msg);
            }
        }
        else
        {
            ssh_message_reply_default(msg);
        }
        ssh_message_free(msg);
    }

    if (!got_shell)
    {
        log_err("No shell request from " + client_user);
        ssh_channel_close(channel);
        ssh_channel_free(channel);
        return;
    }

    std::string metrics_path = create_metrics_file();
    run_pty_session(session, channel, term_cols, term_rows, term_type,
                    self_path, metrics_path, quiz_files, client_user);

    if (!metrics_path.empty())
    {
        std::ifstream mf(metrics_path);
        if (mf.is_open())
        {
            std::string line;
            while (std::getline(mf, line))
                log_info("METRICS [" + client_user + "]: " + line);
            mf.close();
        }
        std::error_code ec;
        std::filesystem::remove(metrics_path, ec);
    }

    if (ssh_channel_is_open(channel))
    {
        ssh_channel_send_eof(channel);
        ssh_channel_close(channel);
    }
    ssh_channel_free(channel);
    log_info("Disconnected: " + client_user);
}

#if defined(_WIN32)
static BOOL WINAPI win_ctrl_handler(DWORD)
{
    g_running = 0;
    return FALSE;   // Let the default handler stop the process.
}
#endif

int serve_main(int port,
               const std::string& password,
               const std::vector<std::string>& quiz_files,
               const std::string& host_key_path,
               int max_clients)
{
    if (!ensure_host_key(host_key_path))
        return 1;

    std::string self_path = current_executable_path();

    ssh_bind sshbind = ssh_bind_new();
    if (!sshbind)
    {
        log_err("ssh_bind_new failed.");
        return 1;
    }

    ssh_bind_options_set(sshbind, SSH_BIND_OPTIONS_BINDPORT, &port);
    ssh_bind_options_set(sshbind, SSH_BIND_OPTIONS_RSAKEY, host_key_path.c_str());

    if (ssh_bind_listen(sshbind) < 0)
    {
        log_err(std::string("Listen failed: ") + ssh_get_error(sshbind));
        ssh_bind_free(sshbind);
        return 1;
    }

    log_info("Certamen SSH server listening on port " + std::to_string(port));
    log_info("Connect: ssh -p " + std::to_string(port) + " <name>@<host>");
    if (password.empty())
        log_info("Auth: open (no password)");
    else
        log_info("Auth: password required");
    log_info("Max clients: " + std::to_string(max_clients));
    for (const auto& f : quiz_files)
        log_info("  Quiz: " + f);

#if defined(_WIN32)
    WSADATA wsadata;
    WSAStartup(MAKEWORD(2, 2), &wsadata);
    SetConsoleCtrlHandler(win_ctrl_handler, TRUE);
    static std::atomic<int> active_clients{0};
#else
    struct sigaction sa{};
    sa.sa_handler = sighandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    int active_clients = 0;
#endif

    while (g_running)
    {
        ssh_session session = ssh_new();
        if (!session) continue;

        long timeout_s = 2;
        ssh_options_set(session, SSH_OPTIONS_TIMEOUT, &timeout_s);

        int rc = ssh_bind_accept(sshbind, session);
        if (rc != SSH_OK)
        {
            ssh_free(session);
            continue;
        }

#if !defined(_WIN32)
        while (waitpid(-1, nullptr, WNOHANG) > 0)
            --active_clients;
#endif

        if (max_clients > 0 && active_clients >= max_clients)
        {
            log_info("Rejecting connection: max clients (" +
                     std::to_string(max_clients) + ") reached.");
            ssh_disconnect(session);
            ssh_free(session);
            continue;
        }

        log_info("Connection accepted (" + std::to_string(active_clients + 1) + "/" +
                 std::to_string(max_clients) + ")");

#if defined(_WIN32)
        // windows has no fork(), each client runs on its own thread
        ++active_clients;
        std::thread([session, password, quiz_files, self_path]() {
            try
            {
                handle_client(session, password, quiz_files, self_path);
            }
            catch (const std::exception& e)
            {
                log_err(std::string("Client thread error: ") + e.what());
            }
            catch (...)
            {
                log_err("Client thread error.");
            }
            ssh_disconnect(session);
            ssh_free(session);
            --active_clients;
        }).detach();
#else
        pid_t pid = fork();
        if (pid == 0)
        {
            ssh_bind_free(sshbind);
            handle_client(session, password, quiz_files, self_path);
            ssh_disconnect(session);
            ssh_free(session);
            _exit(0);
        }
        else if (pid < 0)
        {
            log_err("fork failed: " + std::string(strerror(errno)));
            ssh_disconnect(session);
            ssh_free(session);
        }
        else
        {
            ++active_clients;
            ssh_free(session);
        }
#endif
    }

    log_info("Shutting down.");
#if defined(_WIN32)
    WSACleanup();
#endif
    ssh_bind_free(sshbind);
    return 0;
}
