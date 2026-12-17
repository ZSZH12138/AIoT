#include <windows.h>
#include <algorithm>
#include <cwctype>
#include <iostream>
#include <shellapi.h>
#include <string>
#include <thread>
#include <tlhelp32.h>
#include <vector>
#include <wincrypt.h>
#include <winhttp.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
using namespace winrt;
using namespace Windows::Media::Control;
using namespace Windows::Data::Json;
using namespace Windows::Storage::Streams;
using namespace Windows::Graphics::Imaging;
static void put(JsonObject &j, wchar_t const *k, std::wstring const &v) {
  j.SetNamedValue(k, JsonValue::CreateStringValue(v));
}
static void num(JsonObject &j, wchar_t const *k, double v) {
  j.SetNamedValue(k, JsonValue::CreateNumberValue(v));
}
static void flag(JsonObject &j, wchar_t const *k, bool v) {
  j.SetNamedValue(k, JsonValue::CreateBooleanValue(v));
}
static std::string base64(std::vector<uint8_t> const &data) {
  DWORD n = 0;
  CryptBinaryToStringA(data.data(), (DWORD)data.size(),
                       CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
  std::string s(n, '\0');
  if (!CryptBinaryToStringA(data.data(), (DWORD)data.size(),
                            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, s.data(),
                            &n))
    throw std::runtime_error("base64 failed");
  s.resize(n);
  return s;
}
static std::wstring normalized(std::wstring s) {
  std::wstring r;
  for (auto c : s) {
    WORD kind = 0;
    if (GetStringTypeW(CT_CTYPE1, &c, 1, &kind) &&
        (kind & (C1_SPACE | C1_PUNCT)))
      continue;
    r += towlower(c);
  }
  return r;
}
static DWORD music_pid() {
  HANDLE h = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (h == INVALID_HANDLE_VALUE) return 0;
  PROCESSENTRY32W p = {sizeof(p)};
  std::vector<std::pair<DWORD, DWORD>> processes;
  if (Process32FirstW(h, &p))
    do {
      if (_wcsicmp(p.szExeFile, L"cloudmusic.exe") == 0) {
        processes.emplace_back(p.th32ProcessID, p.th32ParentProcessID);
      }
    } while (Process32NextW(h, &p));
  CloseHandle(h);
  for (const auto &entry : processes) {
    bool child = false;
    for (const auto &other : processes) if (other.first == entry.second) child = true;
    if (!child) return entry.first;
  }
  return 0;
}
static GlobalSystemMediaTransportControlsSession session() {
  auto m =
      GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
  for (auto s : m.GetSessions()) {
    if (_wcsicmp(s.SourceAppUserModelId().c_str(), L"cloudmusic.exe") == 0)
      return s;
  }
  return nullptr;
}
static std::wstring state(GlobalSystemMediaTransportControlsSession const &s) {
  switch (s.GetPlaybackInfo().PlaybackStatus()) {
  case GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing:
    return L"Playing";
  case GlobalSystemMediaTransportControlsSessionPlaybackStatus::Paused:
    return L"Paused";
  case GlobalSystemMediaTransportControlsSessionPlaybackStatus::Stopped:
    return L"Stopped";
  default:
    return L"Other";
  }
}
static JsonObject status(bool cover) {
  JsonObject j;
  auto s = session();
  flag(j, L"ok", bool(s));
  num(j, L"pid", music_pid());
  if (!s) {
    put(j, L"status", L"Unavailable");
    put(j, L"error",
        L"No NetEase media session; open the client and select a track");
    return j;
  }
  auto p = s.TryGetMediaPropertiesAsync().get();
  put(j, L"title", p.Title().c_str());
  put(j, L"artist", p.Artist().c_str());
  put(j, L"album", p.AlbumTitle().c_str());
  put(j, L"status", state(s));
  auto t = s.GetTimelineProperties();
  num(j, L"position", double(t.Position().count()) / 10000000);
  num(j, L"duration", double(t.EndTime().count()) / 10000000);
  flag(j, L"has_cover", bool(p.Thumbnail()));
  if (cover && p.Thumbnail()) {
    try {
      auto stream = p.Thumbnail().OpenReadAsync().get();
      if (stream.Size() > 4 * 1024 * 1024)
        throw std::runtime_error("Cover too large");
      auto decoder = BitmapDecoder::CreateAsync(stream).get();
      if (decoder.PixelWidth() > 8192 || decoder.PixelHeight() > 8192)
        throw std::runtime_error("Cover dimensions too large");
      BitmapTransform transform;
      transform.ScaledWidth(96);
      transform.ScaledHeight(96);
      auto pixels =
          decoder
              .GetPixelDataAsync(BitmapPixelFormat::Bgra8,
                                 BitmapAlphaMode::Ignore, transform,
                                 ExifOrientationMode::IgnoreExifOrientation,
                                 ColorManagementMode::DoNotColorManage)
              .get()
              .DetachPixelData();
      std::vector<uint8_t> rgb;
      rgb.reserve(18432);
      for (uint32_t i = 0; i + 3 < pixels.size(); i += 4) {
        uint16_t v = ((pixels[i + 2] >> 3) << 11) |
                     ((pixels[i + 1] >> 2) << 5) | (pixels[i] >> 3);
        rgb.push_back(v & 255);
        rgb.push_back(v >> 8);
      }
      put(j, L"cover_rgb565", to_hstring(base64(rgb)).c_str());
      num(j, L"cover_width", 96);
      num(j, L"cover_height", 96);
    } catch (...) {
      put(j, L"cover_error", L"Cover unavailable");
    }
  }
  return j;
}
struct HttpHandle {
  HINTERNET h;
  ~HttpHandle() {
    if (h)
      WinHttpCloseHandle(h);
  }
  operator HINTERNET() const { return h; }
};
static std::wstring escape(std::wstring s) {
  auto bytes = to_string(s);
  std::wstring r;
  wchar_t hex[] = L"0123456789ABCDEF";
  for (unsigned char c : bytes) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
      r += c;
    else {
      r += L'%';
      r += hex[c >> 4];
      r += hex[c & 15];
    }
  }
  return r;
}
static JsonArray search(std::wstring q) {
  HttpHandle h{WinHttpOpen(L"MusicBridge/1.0",
                           WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr,
                           0)};
  if (!h.h)
    throw std::runtime_error("HTTP init failed");
  WinHttpSetTimeouts(h, 5000, 5000, 10000, 10000);
  HttpHandle c{WinHttpConnect(h, L"music.163.com", 443, 0)};
  std::wstring path =
      L"/api/search/get/web?s=" + escape(q) + L"&type=1&limit=20&offset=0";
  HttpHandle r{WinHttpOpenRequest(c, L"GET", path.c_str(), nullptr, nullptr,
                                  nullptr, WINHTTP_FLAG_SECURE)};
  DWORD disabled = WINHTTP_DISABLE_REDIRECTS;
  WinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &disabled,
                   sizeof(disabled));
  if (!WinHttpSendRequest(r, L"Referer: https://music.163.com/\r\n", (DWORD)-1,
                          nullptr, 0, 0, 0) ||
      !WinHttpReceiveResponse(r, nullptr))
    throw std::runtime_error("Search network failed");
  DWORD code = 0, len = sizeof(code);
  WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      nullptr, &code, &len, nullptr);
  if (code != 200)
    throw std::runtime_error("Search HTTP failed");
  std::string data;
  for (;;) {
    char b[8192];
    DWORD n = 0;
    if (!WinHttpReadData(r, b, sizeof(b), &n))
      throw std::runtime_error("Search read failed");
    if (!n)
      break;
    if (data.size() + n > 1024 * 1024)
      throw std::runtime_error("Search too large");
    data.append(b, n);
  }
  auto root = JsonObject::Parse(to_hstring(data));
  if (root.GetNamedNumber(L"code", 0) != 200)
    throw std::runtime_error("Search rejected");
  auto songs =
      root.GetNamedObject(L"result").GetNamedArray(L"songs", JsonArray{});
  JsonArray result;
  for (auto v : songs) {
    auto song = v.GetObject();
    JsonObject out;
    num(out, L"id", song.GetNamedNumber(L"id"));
    put(out, L"title", song.GetNamedString(L"name").c_str());
    std::wstring artists;
    JsonArray names;
    for (auto a : song.GetNamedArray(L"artists")) {
      auto name = a.GetObject().GetNamedString(L"name");
      if (!artists.empty())
        artists += L" / ";
      artists += name;
      names.Append(JsonValue::CreateStringValue(name));
    }
    put(out, L"artist", artists);
    out.SetNamedValue(L"artists", names);
    result.Append(out);
  }
  return result;
}
static bool match(JsonObject const &s, std::wstring title,
                  std::wstring artist) {
  if (normalized(s.GetNamedString(L"title").c_str()) != normalized(title))
    return false;
  if (artist.empty())
    return true;
  for (auto a : s.GetNamedArray(L"artists"))
    if (normalized(a.GetString().c_str()) == normalized(artist))
      return true;
  return false;
}
static JsonObject resolve(std::wstring title, std::wstring artist) {
  auto candidates = search(title + L" " + artist);
  JsonObject out;
  JsonArray matches;
  for (auto v : candidates)
    if (match(v.GetObject(), title, artist))
      matches.Append(v);
  if (matches.Size() != 1) {
    flag(out, L"ok", false);
    put(out, L"error",
        matches.Size()
            ? L"Ambiguous exact matches; specify artist/version"
            : L"No exact title and artist match; do not substitute a cover");
    out.SetNamedValue(L"candidates", candidates);
    return out;
  }
  auto chosen = matches.GetAt(0).GetObject();
  flag(out, L"ok", true);
  out.SetNamedValue(L"selected", chosen);
  return out;
}
// Follow the client's actual install location. Never search the working
// directory or PATH for an executable named cloudmusic.exe.
static void launch_client(const wchar_t *args) {
  std::wstring path;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, music_pid());
  if (process) {
    std::vector<wchar_t> buffer(32768);
    DWORD size = (DWORD)buffer.size();
    if (QueryFullProcessImageNameW(process, 0, buffer.data(), &size))
      path.assign(buffer.data(), size);
    CloseHandle(process);
  }
  if (path.empty()) {
    std::vector<wchar_t> buffer(32768);
    DWORD size = GetEnvironmentVariableW(L"AIOT_CLOUDMUSIC_EXE", buffer.data(),
                                         (DWORD)buffer.size());
    if (size && size < buffer.size()) path.assign(buffer.data(), size);
  }
  const auto slash = path.find_last_of(L"\\/");
  if (path.size() < 4 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/') ||
      slash == std::wstring::npos ||
      _wcsicmp(path.c_str() + slash + 1, L"cloudmusic.exe") != 0 ||
      GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
    throw std::runtime_error("Start CloudMusic or set AIOT_CLOUDMUSIC_EXE");
  if ((INT_PTR)ShellExecuteW(nullptr, L"open", path.c_str(), args, nullptr,
                            SW_SHOWNOACTIVATE) <= 32)
    throw std::runtime_error("Client launch failed");
}
static JsonObject play_selected(JsonObject chosen) {
  JsonObject out;
  std::wstring title = chosen.GetNamedString(L"title").c_str();
  std::string payload = "{\"type\":\"song\",\"id\":" +
                        std::to_string((uint64_t)chosen.GetNamedNumber(L"id")) +
                        ",\"cmd\":\"play\"}";
  std::wstring uri =
      std::wstring(L"orpheus://") +
      to_hstring(base64(std::vector<uint8_t>(payload.begin(), payload.end())))
          .c_str();
  std::wstring args = L"--webcmd=\"" + uri + L"\"";
  launch_client(args.c_str());
  for (int i = 0; i < 30; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    auto current = status(false);
    if (current.GetNamedBoolean(L"ok", false) &&
        normalized(current.GetNamedString(L"title").c_str()) ==
            normalized(title) &&
        current.GetNamedString(L"status") == L"Playing") {
      auto expected = normalized(chosen.GetNamedString(L"artist").c_str());
      auto actual = normalized(current.GetNamedString(L"artist").c_str());
      if (actual == expected) {
        current.SetNamedValue(L"selected", chosen);
        return current;
      }
    }
  }
  flag(out, L"ok", false);
  put(out, L"error",
      L"Client did not confirm target playback; account rights or client state "
      L"may prevent playback");
  out.SetNamedValue(L"selected", chosen);
  return out;
}
static JsonObject ensure() {
  if (session()) return status(false);
  launch_client(nullptr);
  for (int i=0;i<40;i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    if (session()) return status(false);
  }
  return status(false);
}
static bool valid_text(std::wstring const& value, bool required) {
  if ((required && value.empty()) || value.size()>128) return false;
  return std::none_of(value.begin(), value.end(), [](wchar_t c){return c<32 || c==127;});
}
static uint64_t positive_id(std::wstring const& value) {
  if (value.empty() || value.size()>15 || !std::all_of(value.begin(),value.end(),[](wchar_t c){return c>=L'0'&&c<=L'9';}))
    throw std::runtime_error("Invalid song ID");
  auto id=std::stoull(value);
  if (!id) throw std::runtime_error("Invalid song ID");
  return id;
}
int wmain(int argc, wchar_t **argv) {
  init_apartment();
  try {
    std::wstring command = argc > 1 ? argv[1] : L"status";
    std::wstring query, artist, title, id;
    bool cover = false;
    for (int i = 2; i < argc; i++) {
      std::wstring a = argv[i];
      if (a == L"--query" && i + 1 < argc)
        query = argv[++i];
      else if (a == L"--artist" && i + 1 < argc)
        artist = argv[++i];
      else if (a == L"--title" && i + 1 < argc)
        title = argv[++i];
      else if (a == L"--id" && i + 1 < argc)
        id = argv[++i];
      else if (a == L"--cover")
        cover = true;
      else
        throw std::runtime_error("Invalid argument");
    }
    JsonObject out;
    if (command == L"status")
      out = status(cover);
    else if (command == L"ensure") out=ensure();
    else if (command == L"play-id") {
      if (!valid_text(title,true) || !valid_text(artist,true)) throw std::runtime_error("Invalid title or artist");
      JsonObject chosen;
      num(chosen,L"id",static_cast<double>(positive_id(id)));
      put(chosen,L"title",title); put(chosen,L"artist",artist);
      out=play_selected(chosen);
    }
    else if (command == L"search" || command == L"play" || command == L"resolve") {
      if (!valid_text(query,true) || !valid_text(artist,false))
        throw std::runtime_error("Invalid query");
      if (command == L"search") {
        flag(out, L"ok", true);
        out.SetNamedValue(L"candidates", search(query + L" " + artist));
      } else {
        out = resolve(query, artist);
        if(command==L"play" && out.GetNamedBoolean(L"ok",false))
          out=play_selected(out.GetNamedObject(L"selected"));
      }
    } else if (command == L"--self-test") {
      JsonObject s;
      put(s, L"title", L"ALL MY FELLAS");
      JsonArray a;
      a.Append(JsonValue::CreateStringValue(L"Frizk"));
      s.SetNamedValue(L"artists", a);
      if (!match(s, L"all my fellas", L"frizk") ||
          match(s, L"ALL MY FELLAS (cover)", L"Frizk") ||
          match(s, L"ALL MY FELLAS", L"Other") ||
          base64({65, 66, 67}) != "QUJD" || positive_id(L"2083395478")!=2083395478ULL ||
          valid_text(L"bad\ntext",true) || valid_text(L"",true) ||
          normalized(L"记得吗，你还学过化学") != normalized(L"记得吗你还学过化学") ||
          normalized(L"“少年锦时”") != normalized(L"少年锦时") ||
          normalized(L"夜空中最亮的星（Live）") == normalized(L"夜空中最亮的星") ||
          normalized(L"夜空中最亮的星（翻唱）") == normalized(L"夜空中最亮的星"))
        throw std::runtime_error("self test failed");
      flag(out, L"ok", true);
      num(out, L"tests", 11);
    } else {
      auto s = session();
      if (!s)
        throw std::runtime_error("No NetEase media session");
      bool accepted = false;
      if (command == L"pause")
        accepted = state(s) == L"Paused" || s.TryPauseAsync().get();
      else if (command == L"resume")
        accepted = state(s) == L"Playing" || s.TryPlayAsync().get();
      else if (command == L"next")
        accepted = s.TrySkipNextAsync().get();
      else if (command == L"previous")
        accepted = s.TrySkipPreviousAsync().get();
      else
        throw std::runtime_error("Unknown command");
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      out = status(false);
      flag(out, L"ok", accepted);
      flag(out, L"accepted", accepted);
    }
    std::cout << to_string(out.Stringify()) << std::endl;
    return out.GetNamedBoolean(L"ok", false) ? 0 : 2;
  } catch (hresult_error const &e) {
    JsonObject j;
    flag(j, L"ok", false);
    put(j, L"error", L"Windows media API failed");
    num(j, L"hresult", (uint32_t)e.code().value);
    std::cout << to_string(j.Stringify()) << std::endl;
    return 1;
  } catch (std::exception const &e) {
    JsonObject j;
    flag(j, L"ok", false);
    put(j, L"error", to_hstring(e.what()).c_str());
    std::cout << to_string(j.Stringify()) << std::endl;
    return 1;
  }
}
