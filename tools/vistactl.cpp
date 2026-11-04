// vistactl - drives a vista app through its REPL (src/repl.cpp)
//
//   vistactl [-n <name>] [--wait <s>] <command> [args...]   one command; its output on stdout, an error
//                                                          on stderr with exit code 1
//   vistactl [-n <name>]                                   a REPL: one command per line
//
// The app serves \\.\pipe\vista-<name> when created with Options::repl = <name>; the name defaults to
// "vista". vistactl waits for the pipe (10 s by default), so it can follow the app's start at once:
//   stories.exe --repl &  vistactl snapshot
// `vistactl help` lists the commands.
#include <windows.h>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace {

std::string utf8(std::wstring_view s) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
  std::string out(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
  return out;
}

std::wstring wide(std::string_view s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring out(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
  return out;
}

void write(FILE* to, const std::string& text) {
  fwrite(text.data(), 1, text.size(), to);
  if (!text.empty() && text.back() != '\n') fputc('\n', to);
  fflush(to);
}

HANDLE connect(const std::wstring& path, int waitSeconds) {
  const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(waitSeconds) * 1000;
  for (;;) {
    HANDLE pipe = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
      DWORD mode = PIPE_READMODE_MESSAGE;
      SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
      return pipe;
    }
    const DWORD error = GetLastError();
    if (GetTickCount64() >= until) return INVALID_HANDLE_VALUE;
    if (error == ERROR_PIPE_BUSY) WaitNamedPipeW(path.c_str(), 1000);
    else Sleep(100);  // not served yet: the app is starting
  }
}

// One request, one reply: false for a broken pipe
bool call(HANDLE pipe, const std::vector<std::string>& words, bool& ok, std::string& text) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartArray();
  for (auto& w : words) writer.String(w.c_str(), static_cast<rapidjson::SizeType>(w.size()));
  writer.EndArray();
  DWORD written = 0;
  if (!WriteFile(pipe, buffer.GetString(), static_cast<DWORD>(buffer.GetSize()), &written, nullptr)) return false;

  std::string reply;
  char chunk[65536];
  for (;;) {
    DWORD read = 0;
    if (ReadFile(pipe, chunk, sizeof chunk, &read, nullptr)) {
      reply.append(chunk, read);
      break;
    }
    if (GetLastError() != ERROR_MORE_DATA) return false;
    reply.append(chunk, read);
  }
  rapidjson::Document d;
  if (d.Parse(reply.c_str()).HasParseError() || !d.IsObject()) {
    ok = false;
    text = "unreadable reply: " + reply;
    return true;
  }
  auto okIt = d.FindMember("ok");
  auto textIt = d.FindMember("text");
  ok = okIt != d.MemberEnd() && okIt->value.IsBool() && okIt->value.GetBool();
  text = textIt != d.MemberEnd() && textIt->value.IsString() ? std::string(textIt->value.GetString(), textIt->value.GetStringLength()) : "";
  return true;
}

// A line as a shell splits it: words apart by spaces, "..." and '...' quoting, \" and \\ in "..."
void split(const std::string& line, size_t& at, std::vector<std::string>& words, size_t count) {
  while (words.size() < count) {
    while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) at++;
    if (at >= line.size()) return;
    std::string word;
    while (at < line.size() && line[at] != ' ' && line[at] != '\t') {
      const char c = line[at++];
      if (c == '"' || c == '\'') {
        while (at < line.size() && line[at] != c) {
          if (c == '"' && line[at] == '\\' && at + 1 < line.size() && (line[at + 1] == '"' || line[at + 1] == '\\')) at++;
          word += line[at++];
        }
        at++;
      } else {
        word += c;
      }
    }
    words.push_back(word);
  }
}

// In the REPL, what follows a command taking script or text is passed as written, quotes and all:
// eval document.querySelector("a").href
std::vector<std::string> parse(const std::string& line) {
  std::vector<std::string> words;
  size_t at = 0;
  split(line, at, words, 1);
  if (!words.empty() && words[0].starts_with("@")) split(line, at, words, 2);
  if (words.empty()) return words;
  const std::string cmd = words.back();
  size_t positional = std::string::npos;
  if (cmd == "eval" || cmd == "js" || cmd == "type" || cmd == "wait") positional = 0;
  else if (cmd == "fill" || cmd == "cdp" || cmd == "dialog" || cmd == "clipboard" || cmd == "ime") positional = 1;
  if (positional == std::string::npos) {
    split(line, at, words, SIZE_MAX);
    return words;
  }
  // its options first: --on <el>, --timeout <ms>, --selector <css>, --quiet <ms>, --frame <f>, --gone, --js
  for (;;) {
    size_t before = at;
    std::vector<std::string> next;
    split(line, at, next, 1);
    if (next.empty() || !next[0].starts_with("--")) {
      at = before;
      break;
    }
    words.push_back(next[0]);
    if (next[0] == "--on" || next[0] == "--timeout" || next[0] == "--selector" || next[0] == "--quiet" || next[0] == "--frame") {
      split(line, at, words, words.size() + 1);
    }
  }
  split(line, at, words, words.size() + positional);
  while (at < line.size() && line[at] == ' ') at++;
  if (at < line.size()) words.push_back(line.substr(at));
  return words;
}

// Files named on the command line are relative to where vistactl runs, not to the app: they go absolute.
// upload <el> <file>...,  screenshot [file] [--on <el>],  trace stop [file],  downloads to <folder>
void absolutize(std::vector<std::string>& words) {
  size_t cmd = !words.empty() && words[0].starts_with("@") ? 1 : 0;
  if (cmd >= words.size()) return;
  const std::string& name = words[cmd];
  size_t skip;  // positional words before the files
  size_t files = SIZE_MAX;
  if (name == "upload") skip = 1;
  else if (name == "screenshot" || name == "shot") skip = 0, files = 1;
  else if (name == "trace" && cmd + 1 < words.size() && words[cmd + 1] == "stop") skip = 1, files = 1;
  else if (name == "downloads" && cmd + 2 < words.size() && words[cmd + 1] == "to" && words[cmd + 2] != "default") skip = 1, files = 1;
  else return;
  size_t positional = 0;
  for (size_t i = cmd + 1; i < words.size(); i++) {
    if (words[i].starts_with("--")) {
      if (words[i] == "--on" || words[i] == "--categories") i++;  // its value
      continue;
    }
    if (positional++ < skip) continue;
    if (positional - skip > files) break;
    std::wstring path = wide(words[i]);
    wchar_t full[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(path.c_str(), MAX_PATH * 4, full, nullptr);
    if (n > 0 && n < MAX_PATH * 4) words[i] = utf8(std::wstring(full, n));
  }
}

bool readLine(std::string& line) {
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  DWORD mode;
  if (GetConsoleMode(in, &mode)) {
    // a console: read it as UTF-16, as it is
    std::wstring w;
    wchar_t buffer[1024];
    for (;;) {
      DWORD read = 0;
      if (!ReadConsoleW(in, buffer, 1024, &read, nullptr) || read == 0) return !w.empty() && (line = utf8(w), true);
      w.append(buffer, read);
      if (w.back() == L'\n') break;
    }
    while (!w.empty() && (w.back() == L'\n' || w.back() == L'\r')) w.pop_back();
    line = utf8(w);
    return true;
  }
  if (!std::getline(std::cin, line)) return false;
  if (!line.empty() && line.back() == '\r') line.pop_back();
  return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  std::wstring name;
  int waitSeconds = 10;
  int i = 1;
  for (; i < argc; i++) {
    std::wstring a = argv[i];
    if ((a == L"-n" || a == L"--name") && i + 1 < argc) name = argv[++i];
    else if (a == L"--wait" && i + 1 < argc) waitSeconds = _wtoi(argv[++i]);
    else break;
  }
  if (name.empty()) name = L"vista";
  const std::wstring path = L"\\\\.\\pipe\\vista-" + name;
  HANDLE pipe = connect(path, waitSeconds);
  if (pipe == INVALID_HANDLE_VALUE) {
    write(stderr, "error: no vista app serves " + utf8(path) + " - is the app running, with Options::repl = \"" + utf8(name) + "\"?");
    return 2;
  }

  bool ok = false;
  std::string text;
  if (i < argc) {
    std::vector<std::string> words;
    for (; i < argc; i++) words.push_back(utf8(argv[i]));
    absolutize(words);
    if (!call(pipe, words, ok, text)) {
      write(stderr, "error: the app closed the connection");
      return 2;
    }
    write(ok ? stdout : stderr, ok ? text : "error: " + text);
    return ok ? 0 : 1;
  }

  DWORD mode;
  const bool console = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode);
  if (console) write(stdout, "connected to " + utf8(path) + " - help lists the commands, exit leaves");
  std::string line;
  for (;;) {
    if (console) {
      fputs("vista> ", stdout);
      fflush(stdout);
    }
    if (!readLine(line) || line == "exit" || line == "quit!") break;
    auto words = parse(line);
    if (words.empty()) continue;
    absolutize(words);
    if (!call(pipe, words, ok, text)) {
      write(stderr, "error: the app closed the connection");
      return 2;
    }
    write(ok ? stdout : stderr, ok ? text : "error: " + text);
  }
  CloseHandle(pipe);
  return 0;
}
