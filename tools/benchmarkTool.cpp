#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct SiteResult {
  std::wstring url;
  std::string line;
  bool ok = false;
};

std::wstring executable_directory() {
  std::vector<wchar_t> buf(32768);
  DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
  if (!n || n >= buf.size()) return L".";
  return std::filesystem::path(std::wstring(buf.data(), n)).parent_path().wstring();
}

std::vector<wchar_t> benchmark_environment(bool no_jit) {
  std::vector<std::wstring> entries;
  std::vector<wchar_t> block;
  LPWCH current = GetEnvironmentStringsW();
  if (current) {
    for (const wchar_t* p = current; *p; p += wcslen(p) + 1) {
      if (_wcsnicmp(p, L"SQRL_NO_JIT=", 12) == 0) continue;
      entries.emplace_back(p);
    }
    FreeEnvironmentStringsW(current);
  }
  if (no_jit) entries.emplace_back(L"SQRL_NO_JIT=1");
  std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) < 0;
  });
  for (const std::wstring& entry : entries) {
    block.insert(block.end(), entry.begin(), entry.end());
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

std::wstring quote(const std::wstring& value) {
  std::wstring out = L"\"";
  for (wchar_t c : value) {
    if (c == L'\"') out += L'\\';
    out += c;
  }
  out += L'\"';
  return out;
}

bool run_site(const std::filesystem::path& browser, const std::wstring& url,
              bool no_jit, bool cpu, SiteResult* result) {
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE read_pipe = nullptr, write_pipe = nullptr;
  if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) return false;
  SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = write_pipe;
  si.hStdError = write_pipe;
  PROCESS_INFORMATION pi{};
  std::wstring cmd = quote(browser.wstring()) + L" --debug " + quote(url);
  if (cpu) cmd += L" --cpu";
  std::vector<wchar_t> env = benchmark_environment(no_jit);
  BOOL created = CreateProcessW(browser.c_str(), &cmd[0], nullptr, nullptr, TRUE,
                                CREATE_UNICODE_ENVIRONMENT, env.data(),
                                browser.parent_path().c_str(), &si, &pi);
  CloseHandle(write_pipe);
  if (!created) {
    CloseHandle(read_pipe);
    return false;
  }
  CloseHandle(pi.hThread);

  std::string pending;
  std::string expected;
  int url_len = WideCharToMultiByte(CP_UTF8, 0, url.c_str(), -1, nullptr, 0, nullptr, nullptr);
  if (url_len > 1) {
    expected.resize((size_t)url_len);
    WideCharToMultiByte(CP_UTF8, 0, url.c_str(), -1, &expected[0], url_len, nullptr, nullptr);
    expected.resize((size_t)url_len - 1);
  }
  const std::string prefix = expected + " loaded in ";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  bool found = false;
  while (std::chrono::steady_clock::now() < deadline) {
    DWORD available = 0;
    if (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
      char buf[4096];
      DWORD got = 0;
      if (ReadFile(read_pipe, buf, (DWORD)std::min<size_t>(sizeof(buf), available), &got, nullptr) && got) {
        pending.append(buf, got);
        size_t newline;
        while ((newline = pending.find('\n')) != std::string::npos) {
          std::string line = pending.substr(0, newline);
          pending.erase(0, newline + 1);
          size_t match = line.find(prefix);
          if (match != std::string::npos && line.find(" (benchmarkTool)", match) != std::string::npos) {
            result->line = line.substr(match);
            found = true;
            break;
          }
        }
        if (found) break;
      }
    } else if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
      break;
    }
    Sleep(20);
  }

  if (found) {
    result->ok = true;
    TerminateProcess(pi.hProcess, 0);
  } else {
    DWORD exit_code = 0;
    if (WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0)
      TerminateProcess(pi.hProcess, 1);
    GetExitCodeProcess(pi.hProcess, &exit_code);
    result->line = expected + " FAILED (browser exit " + std::to_string(exit_code) + ")";
  }
  WaitForSingleObject(pi.hProcess, 5000);
  CloseHandle(pi.hProcess);
  CloseHandle(read_pipe);
  return result->ok;
}

bool write_results(const std::filesystem::path& path,
                   const std::vector<SiteResult>& results) {
  std::ofstream out(path, std::ios::binary);
  if (!out) return false;
  for (const SiteResult& result : results) out << result.line << "\r\n";
  return (bool)out;
}

bool run_phase(const std::filesystem::path& browser,
               const std::filesystem::path& output,
               bool no_jit, bool cpu) {
  const std::vector<std::wstring> urls = {
      L"https://wikipedia.org/", L"https://example.com/",
      L"https://info.cern.ch/", L"https://motherfuckingwebsite.com/"};
  std::vector<SiteResult> results;
  bool all_ok = true;
  for (const std::wstring& url : urls) {
    SiteResult result;
    result.url = url;
    std::wcout << L"Loading " << url << L"..." << std::endl;
    if (!run_site(browser, url, no_jit, cpu, &result)) {
      std::cerr << "Failed: " << result.line << std::endl;
      all_ok = false;
    } else {
      std::cout << result.line << std::endl;
    }
    results.push_back(result);
  }
  if (!write_results(output, results)) {
    std::wcerr << L"Could not write " << output.wstring() << std::endl;
    return false;
  }
  std::wcout << L"Wrote " << output.filename().wstring() << std::endl;
  return all_ok;
}

} // namespace

int main(int argc, char** argv) {
  bool benchmark = false;
  for (int i = 1; i < argc; ++i) if (strcmp(argv[i], "--benchmark") == 0) benchmark = true;
  if (!benchmark) {
    std::wcerr << L"Usage: benchmarkTool.exe --benchmark" << std::endl;
    return 2;
  }

  std::filesystem::path dir(executable_directory());
  std::filesystem::path browser = dir / L"Square.exe";
  if (!std::filesystem::exists(browser)) browser = dir / L"square.exe";
  if (!std::filesystem::exists(browser)) {
    std::wcerr << L"Square.exe was not found beside benchmarkTool.exe" << std::endl;
    return 2;
  }

  bool ok = run_phase(browser, dir / L"benchmark-normal.txt", false, false);
  ok = run_phase(browser, dir / L"benchmark-no-flame.txt", true, false) && ok;
  ok = run_phase(browser, dir / L"benchmark-cpu.txt", false, true) && ok;
  return ok ? 0 : 1;
}

#else
#include <iostream>
int main() {
  std::cerr << "benchmarkTool is currently supported on Windows only.\n";
  return 2;
}
#endif
