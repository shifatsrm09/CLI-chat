// GLU native chat window, tray and PIN prompt.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <json.hpp>
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>
#include <string>
#include <vector>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")

#define ID_TRAY_ICON       2001
#define ID_TRAY_RESTORE    2002
#define ID_TRAY_HIDE       2003
#define ID_TRAY_EXIT       2004
#define IDT_ENGINE 5001
#define IDT_WRONG_FLASH 6001

#define WM_APP_TRAY        (WM_APP + 1)


/* ─── Global State ───────────────────────────────────────────────────────── */
static HINSTANCE        g_hInstance         = NULL;
static HWND             g_hWndHost          = NULL; // Message-only window for Tray
static HWND g_hConsole = NULL, g_edit = NULL, g_history = NULL;

static HBRUSH g_background = NULL;
static HFONT g_font = NULL;
static NOTIFYICONDATAW  g_nid               = {0};
static bool             g_bTrayActive       = false;
static bool             g_bExiting          = false;

static HANDLE           g_hSingleMutex      = NULL;

static HWND             g_hTargetBtnWnd     = NULL;

/* ─── Security PIN State ─────────────────────────────────────────────────── */
static const wchar_t*   GLU_PIN_CODE        = L"CFAT";
static bool             g_bIsLocked         = true; // Starts in locked state
static HWND             g_hPinDialog        = NULL;
static bool             g_bPinSuccess       = false;
static wchar_t          g_szPinInput[8]     = {0};
static int              g_nPinLen           = 0;
static bool             g_bWrongFlash       = false;

/* ─── Forward Declarations ───────────────────────────────────────────────── */
LRESULT CALLBACK TrayHostWndProc(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK PinDialogWndProc(HWND, UINT, WPARAM, LPARAM);

bool PromptForPin(HWND hParent);
void ShowConsole(bool show);
void ShowTrayBalloon(const std::wstring& title, const std::wstring& msg);

void Cleanup();
void OpenSelectTargetDialog();

static void AppendChat(const std::wstring& text) {
    int length = GetWindowTextLengthW(g_history);
    if (length > 500000) {
        SendMessageW(g_history, EM_SETSEL, 0, 100000);
        SendMessageW(g_history, EM_REPLACESEL, FALSE, (LPARAM)L"");
    }
    SendMessageW(g_history, EM_SETSEL, -1, -1);
    SendMessageW(g_history, EM_SETSEL, GetWindowTextLengthW(g_history), -1);
    SendMessageW(g_history, EM_REPLACESEL, FALSE, (LPARAM)text.c_str());
    SendMessageW(g_history, EM_SCROLLCARET, 0, 0);
}

namespace chat {
using Json = nlohmann::json;
namespace fs = std::filesystem;
using std::string;
using std::to_string;
using Time = ULONGLONG;
constexpr size_t MaxFile = 5 * 1024 * 1024;
constexpr size_t Slice = 16384;
constexpr Time Heartbeat = 3000;

string utf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), s.size(), nullptr, 0, nullptr, nullptr);
    string out(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring wide(const string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), s.size(), nullptr, 0);
    std::wstring out(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), s.size(), out.data(), n);
    return out;
}

void print(const string& line) {
    AppendChat(wide(line) + L"\r\n");
}

string trim(const string& text) {
    auto start = text.find_first_not_of(" \r\n\t");
    if (start == string::npos) return {};
    return text.substr(start, text.find_last_not_of(" \r\n\t") - start + 1);
}

string encode(const string& s) {
    string out;
    const char* hex = "0123456789ABCDEF";
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += c;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

string hexBytes(const unsigned char* bytes, size_t size) {
    string out;
    const char* digits = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        out += digits[bytes[i] >> 4];
        out += digits[bytes[i] & 15];
    }
    return out;
}

string newId() {
    unsigned char bytes[12];
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        throw std::runtime_error("Could not create a transfer ID");
    return hexBytes(bytes, sizeof(bytes));
}

string digest(const string& bytes) {
    unsigned char hash[32];
    DWORD length = sizeof(hash);
    if (!CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM, 0, nullptr,
                               (const BYTE*)bytes.data(), bytes.size(), hash, &length))
        throw std::runtime_error("Could not verify file contents");
    return hexBytes(hash, length);
}

string base64(const string& bytes) {
    DWORD length = 4 * ((bytes.size() + 2) / 3) + 1;
    string out(length, 0);
    if (!CryptBinaryToStringA((const BYTE*)bytes.data(), bytes.size(),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &length))
        throw std::runtime_error("Chunk encoding failed");
    out.resize(length);
    return out;
}

string decode(const string& text) {
    DWORD length = Slice;
    string out(length, 0);
    if (text.empty() || !CryptStringToBinaryA(text.data(), text.size(), CRYPT_STRING_BASE64,
                                              (BYTE*)out.data(), &length, nullptr, nullptr) || !length)
        throw std::runtime_error("Invalid chunk");
    out.resize(length);
    return out;
}

// One transport per connection attempt. A stale worker only sees its own queues.
struct Transport {
    std::mutex lock;
    std::condition_variable wake;
    std::deque<string> input, output;
    std::atomic<HINTERNET> socket{nullptr};
    std::atomic<bool> stopped{false};
    std::atomic<DWORD> error{0};

    void stop(DWORD reason = 0) {
        if (reason) error = reason;
        stopped = true;
        wake.notify_all();
        if (auto handle = socket.exchange(nullptr)) WinHttpCloseHandle(handle);
    }

    void send(const Json& frame) {
        string data = frame.dump();
        std::lock_guard guard(lock);
        if (output.size() >= 128) throw std::runtime_error("Send queue full");
        output.push_back(std::move(data));
        wake.notify_one();
    }

    void writeLoop() {
        while (!stopped) {
            std::unique_lock guard(lock);
            wake.wait_for(guard, std::chrono::seconds(1), [&]{ return stopped || !output.empty(); });
            if (stopped || output.empty()) continue;
            string data = std::move(output.front());
            output.pop_front();
            guard.unlock();
            DWORD status = WinHttpWebSocketSend(socket.load(), WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                                data.data(), data.size());
            if (status) stop(status);
        }
    }

    void readLoop() {
        string frame;
        char buffer[16384];
        while (!stopped) {
            DWORD count = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
            DWORD status = WinHttpWebSocketReceive(socket.load(), buffer, sizeof(buffer), &count, &type);
            if (status) { stop(status); return; }
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                USHORT code = 0;
                WinHttpWebSocketQueryCloseStatus(socket.load(), &code, nullptr, 0, &count);
                stop(code);
                return;
            }
            if (frame.size() + count > 131072) throw std::runtime_error("Oversized message");
            frame.append(buffer, count);
            if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) continue;
            if (type != WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) throw std::runtime_error("Invalid frame");
            std::lock_guard guard(lock);
            if (input.size() >= 512) throw std::runtime_error("Receive queue full");
            input.push_back(std::move(frame));
            frame.clear();
        }
    }

    void run(std::wstring url) {
        using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
        URL_COMPONENTS parts = {};
        parts.dwStructSize = sizeof(parts);
        parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = (DWORD)-1;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) return stop(GetLastError());
        std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
        if (path.empty()) path = L"/";
        path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
        Handle session(WinHttpOpen(L"GLU/2.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0), WinHttpCloseHandle);
        if (!session) return stop(GetLastError());
        WinHttpSetTimeouts(session.get(), 10000, 10000, 10000, 15000);
        Handle connection(WinHttpConnect(session.get(), host.c_str(), parts.nPort, 0), WinHttpCloseHandle);
        if (!connection) return stop(GetLastError());
        DWORD flags = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
        Handle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr, nullptr,
                                          nullptr, flags | WINHTTP_FLAG_ESCAPE_DISABLE), WinHttpCloseHandle);
        if (!request || !WinHttpSetOption(request.get(), WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
            !WinHttpSendRequest(request.get(), nullptr, 0, nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(request.get(), nullptr)) return stop(GetLastError());
        socket = WinHttpWebSocketCompleteUpgrade(request.get(), 0);
        if (!socket) return stop(GetLastError());
        request.reset();
        if (stopped) return stop();
        std::thread writer([this] { try { writeLoop(); } catch (...) { stop(); } });
        try { readLoop(); } catch (...) { stop(); }
        stop();
        writer.join();
    }
};

struct Outgoing {
    string filename, payload, hash;
    fs::path source;
    size_t size = 0, count = 0, index = 0;
    bool offered = false, done = false, automatic = false;
    Time next = 0, expires = 0;
    std::deque<std::pair<string, size_t>> retries;
};

struct Incoming {
    string sender, id, filename, hash;
    fs::path target;
    size_t size = 0, bytes = 0, received = 0;
    bool compressed = false;
    std::vector<string> chunks;
    int retries = 0;
    Time deadline = 0;
};

struct Receipt {
    Json frame;
    Time expires;
};

string readFile(const fs::path& file) {
    if (!fs::is_regular_file(file)) throw std::runtime_error("Choose a regular file");
    auto size = fs::file_size(file);
    if (size > MaxFile) throw std::runtime_error("File exceeds 5 MiB");
    std::ifstream stream(file, std::ios::binary);
    string bytes(size, 0);
    if (!stream.read(bytes.data(), size) || stream.peek() != EOF)
        throw std::runtime_error("File unavailable or changing");
    return bytes;
}

struct Client {
    string username, room, clientId, endpoint = "wss://api.cfat.site/ws";
    bool joined = false, returning = false, listing = false;
    Time retryAt = 0, retryDelay = 1000, lastReply = 0, nextPing = 0;
    std::shared_ptr<Transport> transport;
    std::set<string> users;
    fs::path directory, target;
    string targetHash;
    Time nextCheck = 0;
    fs::file_time_type observed{};
    uintmax_t observedSize = 0;
    bool dirty = false;
    std::map<string, Outgoing> outgoing;
    std::map<string, Incoming> incoming;
    std::map<string, Receipt> receipts;

    void action(Json frame) {
        frame["type"] = "action";
        transport->send(frame);
    }

    void selectTarget(const fs::path& file) {
        string hash;
        if (!file.empty()) hash = digest(readFile(file));
        target = file;
        targetHash = hash;
        observed = {};
        dirty = false;
        print(file.empty() ? "Auto-sync disabled" : "Watching: " + file.u8string());
    }

    void queueFile(const fs::path& file, string data, bool automatic) {
        if (outgoing.size() >= 64) throw std::runtime_error("Transfer queue full");
        Outgoing t;
        t.source = file;
        t.automatic = automatic;
        t.filename = file.filename().u8string();
        t.size = data.size();
        t.hash = digest(data);
        size_t length = 0;
        std::unique_ptr<void, decltype(&mz_free)> compressed(
            tdefl_compress_mem_to_heap(data.data(), data.size(), &length, TDEFL_DEFAULT_MAX_PROBES), mz_free);
        if (compressed && length < data.size()) t.payload.assign((char*)compressed.get(), length);
        else t.payload = std::move(data);
        t.count = (t.payload.size() + Slice - 1) / Slice;
        print((automatic ? "[Auto-sync] " : "Sending ") + t.filename + " (" + to_string(t.size) + " bytes)");
        outgoing.emplace(newId(), std::move(t));
    }

    void watch(Time now) {
        if (target.empty() || now < nextCheck) return;
        nextCheck = now + 400;
        std::error_code ec;
        auto stamp = fs::last_write_time(target, ec);
        if (ec) { dirty = true; return; }
        auto size = fs::file_size(target, ec);
        if (ec) return;
        if (stamp != observed || size != observedSize) {
            observed = stamp;
            observedSize = size;
            dirty = true;
            return; // Give editors time to finish replacing the file.
        }
        if (!dirty) return;
        for (auto& [id, t] : outgoing)
            if (t.automatic && !t.done && t.source == target) return;
        if (size > MaxFile) {
            dirty = false;
            print("Target exceeds 5 MiB");
            return;
        }
        try {
            auto data = readFile(target);
            if (digest(data) != targetHash) queueFile(target, std::move(data), true);
            dirty = false;
        } catch (const std::exception& e) {
            print(e.what());
            nextCheck = now + 3000;
        }
    }

    void sendChunk(const string& id, Outgoing& t, size_t index, const string& to) {
        Json frame = {{"action","file_chunk"},{"id",id},{"index",index},{"i",index},
                      {"n",t.count},{"totalChunks",t.count},{"excludeSelf",true},
                      {"d",base64(t.payload.substr(index * Slice, Slice))}};
        if (!to.empty()) frame["to"] = to;
        action(frame);
    }

    void transmit(Time now) {
        for (auto& [id, t] : outgoing) {
            if (!t.retries.empty()) {
                auto [peer, index] = t.retries.front();
                sendChunk(id, t, index, peer);
                t.retries.pop_front();
                if (t.retries.empty() || t.retries.front().first != peer)
                    action({{"action","file_done"},{"to",peer},{"id",id},{"totalChunks",t.count}});
                return;
            }
            if (t.done || now < t.next) continue;
            if (!t.offered) {
                action({{"action","file_offer"},{"filename",t.filename},{"id",id},{"size",t.size},
                        {"compressed",t.payload.size() < t.size},{"sha256",t.hash},
                        {"totalChunks",t.count},{"excludeSelf",true}});
                t.offered = true;
                t.next = now + 150;
            } else if (t.index < t.count) {
                sendChunk(id, t, t.index, "");
                ++t.index;
            } else {
                action({{"action","file_done"},{"id",id},{"totalChunks",t.count},{"excludeSelf",true}});
                t.done = true;
                t.expires = now + 120000;
                if (t.automatic && target == t.source) targetHash = t.hash;
                print("Sent to room: " + t.filename);
            }
            return;
        }
    }

    void receipt(const Incoming& t, const string& result, const string& reason = "") {
        Json reply = {{"action","file_receipt"},{"to",t.sender},{"id",t.id},
                      {"result",result},{"reason",reason}};
        receipts[t.id] = {reply, GetTickCount64() + 180000};
        action(reply);
    }

    void finish(Incoming& t) {
        string bytes;
        for (auto& chunk : t.chunks) bytes += chunk;
        if (t.compressed) {
            string raw(t.size, 0);
            if (tinfl_decompress_mem_to_mem(raw.data(), raw.size(), bytes.data(), bytes.size(), 0) != t.size)
                throw std::runtime_error("Decompression failed");
            bytes.swap(raw);
        }
        string hash = digest(bytes);
        if (bytes.size() != t.size || (!t.hash.empty() && hash != t.hash))
            throw std::runtime_error("File verification failed");
        auto name = wide(t.filename);
        bool match = !target.empty() && target == t.target &&
                     _wcsicmp(target.filename().c_str(), name.c_str()) == 0;
        fs::path destination = match ? target : directory / name;
        if (!match && fs::exists(destination)) {
            // Never overwrite the running app or unrelated local files.
            destination = directory / (wide(newId()) + L"-" + name);
        }
        fs::path temp = destination.parent_path() / wide(".glu-" + newId() + ".tmp");
        HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create file");
        DWORD written = 0;
        bool ok = WriteFile(file, bytes.data(), bytes.size(), &written, nullptr) && written == bytes.size();
        CloseHandle(file);
        if (!ok || !MoveFileExW(temp.c_str(), destination.c_str(), match ? MOVEFILE_REPLACE_EXISTING : 0)) {
            DeleteFileW(temp.c_str());
            throw std::runtime_error("Save failed. Check folder permissions and file locks");
        }
        if (match) targetHash = hash;
        print("File saved: " + destination.u8string());
        receipt(t, match ? "target" : "saved");
    }

    void missing(Incoming& t) {
        Json indices = Json::array();
        for (size_t i = 0; i < t.chunks.size() && indices.size() < 50; ++i)
            if (t.chunks[i].empty()) indices.push_back(i);
        action({{"action","file_request_chunks"},{"id",t.id},{"to",t.sender},{"missing",indices}});
        t.deadline = GetTickCount64() + 2500;
        ++t.retries;
    }

    void receiveFile(const Json& m, const string& sender, const string& kind) {
        string id = m.at("id");
        if (id.empty() || id.size() > 128) return;
        if (kind == "file_offer") {
            if (auto it = receipts.find(id); it != receipts.end()) {
                if (it->second.frame["to"] == sender) action(it->second.frame);
                return;
            }
            if (!incoming.count(id)) {
                Incoming t;
                t.id = id;
                t.sender = sender;
                t.filename = m.at("filename").get<string>();
                t.size = m.at("size").get<size_t>();
                t.target = target;
                t.hash = m.value("sha256", "");
                t.compressed = m.contains("compressed") && (m["compressed"] == 1 || m["compressed"] == true);
                size_t count = m.at("totalChunks").get<size_t>();
                if (t.size > MaxFile || count > 320 || (count == 0) != (t.size == 0) ||
                    incoming.size() >= 16 || t.filename.empty() || t.filename == "." || t.filename == ".." ||
                    t.filename.find_first_of("/\\:<>\"|?*") != string::npos || t.filename.find('\0') != string::npos) {
                    receipt(t, "failed", "Invalid name, size or transfer limit");
                    return;
                }
                t.chunks.resize(count);
                t.deadline = GetTickCount64() + 2500;
                print("Receiving " + t.filename + " from " + sender);
                incoming.emplace(id, std::move(t));
            }
        }
        auto it = incoming.find(id);
        if (it == incoming.end() || it->second.sender != sender) return;
        auto& t = it->second;
        try {
            if (kind == "file_cancel") {
                print("Cancelled: " + t.filename);
                incoming.erase(it);
                return;
            }
            if (kind == "file_offer") action({{"action","file_accept"},{"to",sender},{"id",id}});
            if (kind == "file_chunk") {
                size_t index = m.value("index", m.value("i", -1));
                if (index >= t.chunks.size() || !t.chunks[index].empty()) return;
                string part = decode(m.value("d", m.value("data", "")));
                t.bytes += part.size();
                if (t.bytes > MaxFile) throw std::runtime_error("Transfer too large");
                t.chunks[index] = std::move(part);
                ++t.received;
                t.retries = 0;
                t.deadline = GetTickCount64() + 2500;
            }
            if (t.received < t.chunks.size()) {
                if (kind == "file_done") missing(t);
                return;
            }
            finish(t);
        } catch (const std::exception& e) {
            print("Receive failed: " + string(e.what()));
            receipt(t, "failed", "Unable to verify or save file");
        }
        incoming.erase(it);
    }

    void onAction(const Json& m) {
        string sender = m.value("fromUser", m.value("user", ""));
        string kind = m.value("action", "");
        if (sender.empty() || sender == username) return;
        if (kind == "peer_ping") {
            if (m.contains("id") && m["id"].is_number_integer())
                action({{"action","peer_pong"},{"to",sender},{"id",m["id"]}});
        } else if (kind == "whisper") {
            print("[PM from " + sender + "] " + m.value("message", ""));
        } else if (kind == "file_offer" || kind == "file_chunk" || kind == "file_done" || kind == "file_cancel") {
            receiveFile(m, sender, kind);
        } else if (kind.rfind("file_", 0) == 0) {
            auto found = outgoing.find(m.value("id", ""));
            if (found == outgoing.end()) return;
            auto& t = found->second;
            if (kind == "file_accept") t.next = 0;
            if (kind == "file_reject") print(sender + " declined " + t.filename);
            if (kind == "file_receipt")
                print("[Delivery] " + sender + " · " + t.filename + " · " + m.value("result","") + " " + m.value("reason",""));
            if (kind == "file_request_chunks") {
                for (auto& index : m.at("missing")) {
                    if (t.retries.size() >= 320) break;
                    if (index.is_number_unsigned() && index.get<size_t>() < t.count)
                        t.retries.emplace_back(sender, index.get<size_t>());
                }
            }
        }
    }

    void disconnect() {
        if (transport) transport->stop();
        transport.reset();
        joined = false;
        users.clear();
    }

    void rejectRoom(bool full) {
        disconnect();
        incoming.clear();
        outgoing.clear();
        receipts.clear();
        if (returning && !target.empty()) selectTarget({});
        returning = false;
        room.clear();
        print(full ? "Room full (2 people maximum)" : "Only one web client per room");
        prompt();
    }

    void renameUser() {
        disconnect();
        username.clear();
        print("Username taken. Enter another username:");
    }

    void frame(const Json& m) {
        string type = m.value("type", "");
        if (type == "pong") {
            lastReply = GetTickCount64();
            retryDelay = 1000;
        } else if (type == "room_state" || type == "user_joined" || type == "user_left") {
            if (m.contains("users") && m["users"].is_array()) {
                users.clear();
                for (auto& name : m["users"]) if (name.is_string()) users.insert(name.get<string>());
            }
            if (type == "room_state") {
                if (!joined) {
                    joined = true;
                    print("Connected · Room " + room + " · User " + username);
                    if (returning) action({{"action","peer_reconnected"},{"excludeSelf",true}});
                    returning = true;
                    for (auto& [id, t] : outgoing) {
                        if (!t.done) { t.offered = false; t.index = 0; }
                    }
                    for (auto& [id, t] : incoming) missing(t);
                }
                if (listing) {
                    string list = "Online:";
                    for (auto& name : users) list += "  " + name;
                    print(list);
                    listing = false;
                }
            } else {
                string name = m.value("user", "");
                if (type == "user_joined") users.insert(name);
                else users.erase(name);
                if (name != username) print(name + (type == "user_joined" ? " joined" : " left"));
            }
        } else if (type == "chat") {
            string name = m.value("user", "");
            if (name != username) print(name + ": " + m.value("message", ""));
        } else if (type == "action" || type == "game") onAction(m);
        else if (type == "system") print(m.value("message", ""));
        else if (type == "error") {
            string code = m.value("code", "");
            if (code == "ROOM_FULL" || code == "WEB_LIMIT") rejectRoom(code == "ROOM_FULL");
            else if (code == "USERNAME_TAKEN") renameUser();
            else print(m.value("error", m.value("message", "Server error")));
        }
    }

    void connect(Time now) {
        string url = endpoint;
        if (url.rfind("wss://",0) == 0) url.replace(0,3,"https");
        else if (url.rfind("ws://",0) == 0) url.replace(0,2,"http");
        else throw std::runtime_error("Expected a ws:// or wss:// address");
        url += url.find('?') == string::npos ? "?" : "&";
        url += "room=" + encode(room) + "&user=" + encode(username) + "&clientId=" + clientId + "&game=chat";
        lastReply = now;
        nextPing = now + Heartbeat;
        transport = std::make_shared<Transport>();
        std::thread([link = transport, address = wide(url)] {
            try { link->run(address); }
            catch (...) { link->stop(); }
        }).detach();
        print("Connecting to " + room + "…");
    }

    void tick() {
        Time now = GetTickCount64();
        if (username.empty() || room.empty()) return;
        if (!transport) {
            if (now >= retryAt) connect(now);
            return;
        }
        std::deque<string> frames;
        {
            std::lock_guard guard(transport->lock);
            frames.swap(transport->input);
        }
        for (auto& data : frames) {
            try { frame(Json::parse(data)); }
            catch (const Json::exception&) { print("Ignored malformed server message"); }
            if (!transport) return;
        }
        if (transport->stopped) {
            if (transport->error == 4004 || transport->error == 4005)
                return rejectRoom(transport->error == 4004);
            if (transport->error == 4003) return renameUser();
            throw std::runtime_error("Connection closed (" + to_string(transport->error.load()) + ")");
        }
        if (now > lastReply + 15000) throw std::runtime_error("Connection timed out");
        if (!joined) return;
        if (now >= nextPing) {
            transport->send({{"type","ping"}});
            if (users.size() > 1) action({{"action","peer_ping"},{"id",now},{"excludeSelf",true}});
            nextPing = now + Heartbeat;
        }
        // The relay doesn't store files. Keep offline edits pending until a
        // recipient joins, then read the latest version from disk.
        if (users.size() > 1) {
            watch(now);
            transmit(now);
        } else {
            for (auto& [id, t] : outgoing) {
                if (!t.done && t.offered) {
                    t.offered = false;
                    t.index = 0;
                }
            }
        }
        for (auto it = incoming.begin(); it != incoming.end();) {
            auto& t = it->second;
            if (now >= t.deadline) {
                if (t.retries >= 5) {
                    print("Transfer timed out: " + t.filename);
                    receipt(t, "failed", "Missing chunks");
                    it = incoming.erase(it);
                    continue;
                }
                missing(t);
            }
            ++it;
        }
        for (auto it = outgoing.begin(); it != outgoing.end();) {
            if (it->second.done && now >= it->second.expires) it = outgoing.erase(it);
            else ++it;
        }
        for (auto it = receipts.begin(); it != receipts.end();) {
            if (now >= it->second.expires) it = receipts.erase(it);
            else ++it;
        }
    }

    void poll() {
        try { tick(); }
        catch (const std::exception& e) {
            disconnect();
            retryAt = GetTickCount64() + retryDelay;
            print(string(e.what()) + " · reconnecting in " + to_string(retryDelay / 1000) + "s");
            retryDelay = std::min<Time>(retryDelay * 2, 15000);
        }
    }

    void start() {
        directory = fs::current_path();
        clientId = "cli-" + newId();
        int count = 0;
        LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &count);
        bool quiet = false;
        for (int i = 1; args && i < count; ++i) {
            string arg = utf8(args[i]);
            size_t split = arg.find('=');
            string key = arg.substr(0, split);
            if (key == "-s") { quiet = true; continue; }
            if (split == string::npos && i+1 >= count) continue;
            string value = trim(split == string::npos ? utf8(args[++i]) : arg.substr(split+1));
            if (key == "--room" || key == "-r") room = value;
            if (key == "--user" || key == "-u") username = value;
            if (key == "--ws-url") endpoint = value;
        }
        if (args) LocalFree(args);
        if (!quiet) print("glu · Type /help for commands");
        prompt();
    }

    void prompt() {
        if (username.empty()) print("Username:");
        else if (room.empty()) print("Room code (Enter for 6767):");
        else { retryAt = 0; retryDelay = 1000; }
    }

    void submit(string line) {
        line = trim(line);
        if (line == "/quit" || line == "/exit") {
            PostMessageW(g_hWndHost, WM_CLOSE, 0, 0);
            return;
        }
        if (username.empty() || room.empty()) {
            if (username.empty()) username = utf8(wide(line).substr(0,24));
            else room = line.empty() ? "6767" : utf8(wide(line).substr(0,35));
            return prompt();
        }
        if (line.empty()) return;
        size_t pos = line.find(' ');
        string cmd = line.substr(0, pos);
        string arg = pos == string::npos ? "" : trim(line.substr(pos+1));
        if (cmd == "/target" || cmd == "/send") {
            if (arg.size() >= 2 && (arg.front() == '"' || arg.front() == '\'') && arg.back() == arg.front())
                arg = arg.substr(1, arg.size()-2);
            if (cmd == "/target" && arg.empty()) return print(target.empty() ? "No target" : target.u8string());
            if (cmd == "/target" && (arg == "off" || arg == "stop" || arg == "clear")) return selectTarget({});
            if (arg.empty()) return print("Usage: /send <path>");
            auto file = (directory / wide(arg)).lexically_normal();
            if (cmd == "/target") return selectTarget(file);
            if (!joined) return print("Not connected");
            if (users.size() < 2) return print("No recipient in room");
            return queueFile(file, readFile(file), false);
        }
        if (cmd == "/help") print("/list   /room [name]   /w <user> <message>   /dir   /ls   /send <path>   /target [path|off]   /quit");
        else if (cmd == "/dir") print(directory.u8string());
        else if (cmd == "/ls") {
            for (auto& item : fs::directory_iterator(directory))
                print(item.path().filename().u8string() + (item.is_directory() ? "/" : ""));
        } else if (cmd == "/room") {
            if (arg.empty() || arg == room) return print("Room: " + room);
            disconnect();
            outgoing.clear();
            incoming.clear();
            receipts.clear();
            if (!target.empty()) selectTarget({});
            room = utf8(wide(arg).substr(0,35));
            returning = false;
            prompt();
        } else if (!joined) print("Not connected");
        else if (cmd == "/list") {
            listing = true;
            transport->send({{"type","get_room_state"}});
        } else if (cmd == "/w") {
            auto space = arg.find(' ');
            if (space == string::npos) return print("Usage: /w <user> <message>");
            action({{"action","whisper"},{"to",arg.substr(0,space)},{"message",arg.substr(space+1)}});
        } else if (line.front() == '/') print("Unknown command. Type /help");
        else transport->send({{"type","chat"},{"text",line}});
    }
};

static Client client;
} // namespace chat

static void DarkTitleBar(HWND window) {
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    using SetAttribute = HRESULT (WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
    auto set = (SetAttribute)GetProcAddress(dwm, "DwmSetWindowAttribute");
    if (set) {
        BOOL dark = TRUE;
        if (FAILED(set(window, 20, &dark, sizeof(dark))))
            set(window, 19, &dark, sizeof(dark));
        COLORREF caption = RGB(22,25,28);
        set(window, 35, &caption, sizeof(caption)); // DWMWA_CAPTION_COLOR on Windows 11
    }
    FreeLibrary(dwm);
}

static LRESULT CALLBACK ChatProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
            ShowConsole(false);
            return 0;
        case WM_SETFOCUS:
            SetFocus(g_edit);
            return 0;
        case WM_GETMINMAXINFO:
            ((MINMAXINFO*)lp)->ptMinTrackSize = {420, 260};
            return 0;
        case WM_SIZE: {
            if (wp == SIZE_MINIMIZED || !g_edit) return 0;
            int w = LOWORD(lp), h = HIWORD(lp);
            MoveWindow(g_history, 12, 12, w-24, h-68, TRUE);
            MoveWindow(g_edit, 20, h-37, w-168, 20, TRUE);
            MoveWindow(g_hTargetBtnWnd, w-130, h-42, 118, 30, TRUE);
            InvalidateRect(window, NULL, TRUE);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(window, &ps);
            RECT area;
            GetClientRect(window, &area);
            RECT field = {12, area.bottom-42, area.right-140, area.bottom-12};
            HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
            SetDCBrushColor(dc, RGB(32,36,41));
            FillRect(dc, &field, brush);
            SetDCBrushColor(dc, GetFocus() == g_edit ? RGB(94,132,132) : RGB(60,67,75));
            FrameRect(dc, &field, brush);
            EndPaint(window, &ps);
            return 0;
        }
        case WM_DRAWITEM: {
            auto item = (DRAWITEMSTRUCT*)lp;
            if (item->hwndItem != g_hTargetBtnWnd) break;
            HDC dc = item->hDC;
            int saved = SaveDC(dc);
            RECT box = item->rcItem;
            HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
            SetDCBrushColor(dc, item->itemState & ODS_SELECTED ? RGB(35,45,50) : RGB(46,54,61));
            FillRect(dc, &box, brush);
            SetDCBrushColor(dc, item->itemState & ODS_FOCUS ? RGB(94,132,132) : RGB(68,79,87));
            FrameRect(dc, &box, brush);
            SelectObject(dc, (HFONT)SendMessageW(item->hwndItem, WM_GETFONT, 0, 0));
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(225,232,235));
            DrawTextW(dc, L"Select Target", -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RestoreDC(dc, saved);
            return TRUE;
        }
        case WM_COMMAND:
            if ((HWND)lp == g_edit && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS))
                InvalidateRect(window, NULL, FALSE);
            if ((HWND)lp == g_hTargetBtnWnd && HIWORD(wp) == BN_CLICKED) {
                OpenSelectTargetDialog();
                SetFocus(g_edit);
                return 0;
            }
            break;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
            SetTextColor((HDC)wp, RGB(230,236,232));
            if ((HWND)lp == g_edit) {
                SetBkColor((HDC)wp, RGB(32,36,41));
                SetDCBrushColor((HDC)wp, RGB(32,36,41));
                return (LRESULT)GetStockObject(DC_BRUSH);
            }
            SetBkColor((HDC)wp, RGB(22,25,28));
            return (LRESULT)g_background;
    }
    return DefWindowProcW(window, msg, wp, lp);
}

static void SubmitLine() {
    wchar_t line[4097];
    GetWindowTextW(g_edit, line, 4097);
    AppendChat(std::wstring(L"> ") + line + L"\r\n");
    SetWindowTextW(g_edit, L"");
    try { chat::client.submit(chat::utf8(line)); }
    catch (const std::exception& e) { chat::print(e.what()); }
}

/* ─── Custom PIN Dialog Window Procedure (Card-Based Display) ────────────── */
LRESULT CALLBACK PinDialogWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_nPinLen = 0;
            g_szPinInput[0] = L'\0';
            g_bWrongFlash = false;

            DarkTitleBar(hWnd);
            return 0;
        }

        case WM_TIMER: {
            if (wParam == IDT_WRONG_FLASH) {
                KillTimer(hWnd, IDT_WRONG_FLASH);
                g_bWrongFlash = false;
                g_nPinLen = 0;
                g_szPinInput[0] = L'\0';
                InvalidateRect(hWnd, NULL, FALSE);
            }
            return 0;
        }

        case WM_CHAR: {
            if (g_bWrongFlash) return 0;

            wchar_t ch = (wchar_t)wParam;

            // Backspace deletes last character
            if (ch == VK_BACK) {
                if (g_nPinLen > 0) {
                    g_nPinLen--;
                    g_szPinInput[g_nPinLen] = L'\0';
                    InvalidateRect(hWnd, NULL, FALSE);
                }
                return 0;
            }

            // Escape cancels
            if (ch == VK_ESCAPE) {
                g_bPinSuccess = false;
                DestroyWindow(hWnd);
                return 0;
            }

            // Printable characters
            if (ch >= 32 && ch < 127) {
                if (g_nPinLen < 4) {
                    // Display uppercase as in the mockup
                    g_szPinInput[g_nPinLen++] = (wchar_t)towupper(ch);
                    g_szPinInput[g_nPinLen] = L'\0';
                    InvalidateRect(hWnd, NULL, FALSE);

                    // When 4 characters are entered, validate!
                    if (g_nPinLen == 4) {
                        if (_wcsicmp(g_szPinInput, GLU_PIN_CODE) == 0) {
                            g_bPinSuccess = true;
                            UpdateWindow(hWnd);
                            Sleep(80); // Brief visual confirmation
                            DestroyWindow(hWnd);
                        } else {
                            // Flash cards in warning red and clear
                            g_bWrongFlash = true;
                            InvalidateRect(hWnd, NULL, FALSE);
                            SetTimer(hWnd, IDT_WRONG_FLASH, 280, NULL);
                        }
                    }
                }
                return 0;
            }
            break;
        }

        case WM_KEYDOWN: {
            if (wParam == VK_BACK) {
                if (!g_bWrongFlash && g_nPinLen > 0) {
                    g_nPinLen--;
                    g_szPinInput[g_nPinLen] = L'\0';
                    InvalidateRect(hWnd, NULL, FALSE);
                }
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                g_bPinSuccess = false;
                DestroyWindow(hWnd);
                return 0;
            }
            break;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);

            RECT clientRect;
            GetClientRect(hWnd, &clientRect);
            int W = clientRect.right - clientRect.left;
            int H = clientRect.bottom - clientRect.top;

            // Double Buffering for 100% flicker-free rendering
            HDC hdcMem = CreateCompatibleDC(hdc);
            HBITMAP hbmMem = CreateCompatibleBitmap(hdc, W, H);
            HBITMAP hbmOld = (HBITMAP)SelectObject(hdcMem, hbmMem);

            // 1. Fill Background: Exact #251B2D (RGB 37, 27, 45)
            HBRUSH hbrBg = CreateSolidBrush(RGB(37, 27, 45));
            FillRect(hdcMem, &clientRect, hbrBg);
            DeleteObject(hbrBg);

            // 2. Card Layout (Exact dimensions from mockup):
            // Width: 94px, Height: 132px, Spacing: 42px
            const int cardW = 94;
            const int cardH = 132;
            const int cardGap = 42;
            const int totalW = 4 * cardW + 3 * cardGap; // 502px
            const int startX = (W - totalW) / 2;
            const int startY = (H - cardH) / 2;

            // Card brushes: Normal (#333333 / RGB 51,51,51) vs Wrong PIN flash
            HBRUSH hbrCardNormal = CreateSolidBrush(RGB(51, 51, 51));
            HBRUSH hbrCardWrong  = CreateSolidBrush(RGB(110, 32, 42));
            HBRUSH hbrCard = g_bWrongFlash ? hbrCardWrong : hbrCardNormal;

            // Font for letters: Segoe UI, ~74px height, clean crisp bold
            HFONT hFontLetter = CreateFontW(
                74, 0, 0, 0, FW_REGULAR, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
            );
            HFONT hFontOld = (HFONT)SelectObject(hdcMem, hFontLetter);

            SetBkMode(hdcMem, TRANSPARENT);
            SetTextColor(hdcMem, RGB(255, 255, 255)); // Crisp White

            // Draw the 4 cards
            for (int i = 0; i < 4; ++i) {
                int cx = startX + i * (cardW + cardGap);
                RECT rcCard = { cx, startY, cx + cardW, startY + cardH };

                // Draw card rectangle
                FillRect(hdcMem, &rcCard, hbrCard);

                // Draw typed character centered in card
                if (i < g_nPinLen && !g_bWrongFlash) {
                    wchar_t ch = g_szPinInput[i];
                    DrawTextW(hdcMem, &ch, 1, &rcCard, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
            }

            SelectObject(hdcMem, hFontOld);
            DeleteObject(hFontLetter);
            DeleteObject(hbrCardNormal);
            DeleteObject(hbrCardWrong);

            // Copy backbuffer to screen
            BitBlt(hdc, 0, 0, W, H, hdcMem, 0, 0, SRCCOPY);

            SelectObject(hdcMem, hbmOld);
            DeleteObject(hbmMem);
            DeleteDC(hdcMem);

            EndPaint(hWnd, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1; // Handled in double-buffered WM_PAINT

        case WM_CLOSE: {
            g_bPinSuccess = false;
            DestroyWindow(hWnd);
            return 0;
        }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

/* ─── Security PIN Prompt (Modal Window) ─────────────────────────────────── */
bool PromptForPin(HWND hParent) {
    if (g_hPinDialog && IsWindow(g_hPinDialog)) {
        ShowWindow(g_hPinDialog, SW_RESTORE);
        SetForegroundWindow(g_hPinDialog);
        return false;
    }

    g_bPinSuccess = false;

    static bool s_classRegistered = false;
    if (!s_classRegistered) {
        WNDCLASSEXW wcp = { sizeof(wcp) };
        wcp.lpfnWndProc   = PinDialogWndProc;
        wcp.hInstance     = g_hInstance;
        wcp.lpszClassName = L"GLUPinDialogClass";
        wcp.hIcon         = (HICON)LoadImageW(g_hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
        wcp.hIconSm       = (HICON)LoadImageW(g_hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_SHARED);
        wcp.hCursor       = LoadCursorW(NULL, IDC_ARROW);
        wcp.hbrBackground = NULL;

        RegisterClassExW(&wcp);
        s_classRegistered = true;
    }

    // Sized to match the exact mockup proportions: ~760 x 400 client area
    RECT wr = { 0, 0, 760, 400 };
    DWORD dwStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectEx(&wr, dwStyle, FALSE, 0);

    int winW = wr.right - wr.left;
    int winH = wr.bottom - wr.top;
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    int posX = (screenW - winW) / 2;
    int posY = (screenH - winH) / 2;

    HWND hDlg = CreateWindowExW(
        0,
        L"GLUPinDialogClass",
        L"\u2713 glu",
        dwStyle,
        posX, posY, winW, winH,
        NULL, NULL, g_hInstance, NULL
    );

    if (!hDlg) return false;

    g_hPinDialog = hDlg;

    HICON hIcon = (HICON)LoadImageW(g_hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_SHARED);
    if (hIcon) {
        SendMessageW(hDlg, WM_SETICON, ICON_SMALL, (LPARAM)hIcon);
    }

    ShowWindow(hDlg, SW_SHOW);
    SetForegroundWindow(hDlg);

    // Modal message loop
    MSG msg;
    while (IsWindow(hDlg) && GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_hPinDialog = NULL;
    return g_bPinSuccess;
}

/* ─── Entry Point ────────────────────────────────────────────────────────── */
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    g_hInstance = hInstance;

    // 1. Single Instance Protection: restore existing session if already running
    g_hSingleMutex = CreateMutexW(NULL, FALSE, L"Local\\GLUChatSingleInstanceMutex");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND hWndExisting = FindWindowW(L"GLUChatTrayHostClass", L"GLUChatHost");
        if (!hWndExisting) {
            hWndExisting = FindWindowW(L"CLIChatTrayHostClass", L"CLIChatHost");
        }
        if (hWndExisting) {
            PostMessageW(hWndExisting, WM_APP_TRAY, 0, WM_LBUTTONDBLCLK);
        }
        if (g_hSingleMutex) CloseHandle(g_hSingleMutex);
        return 0;
    }

    // Load custom app icon from resources
    HICON hAppIcon = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
    if (!hAppIcon) {
        hAppIcon = LoadIconW(NULL, IDI_APPLICATION);
    }
    HICON hAppIconSmall = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_SHARED);
    if (!hAppIconSmall) {
        hAppIconSmall = hAppIcon;
    }

    g_background = CreateSolidBrush(RGB(22,25,28));
    WNDCLASSEXW chat = {sizeof(chat)};
    chat.hInstance = hInstance;
    chat.lpfnWndProc = ChatProc;
    chat.lpszClassName = L"GluChatWindow";
    chat.hIcon = hAppIcon;
    chat.hIconSm = hAppIconSmall;
    chat.hCursor = LoadCursorW(NULL, IDC_ARROW);
    chat.hbrBackground = g_background;
    RegisterClassExW(&chat);
    g_hConsole = CreateWindowW(chat.lpszClassName, L"glu", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 860, 540, NULL, NULL, hInstance, NULL);
    if (!g_hConsole) { Cleanup(); return 1; }
    DarkTitleBar(g_hConsole);
    DWORD child = WS_CHILD | WS_VISIBLE;
    g_history = CreateWindowW(L"EDIT", L"", child | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
        0,0,0,0, g_hConsole, NULL, hInstance, NULL);
    g_hTargetBtnWnd = CreateWindowW(L"BUTTON", L"Select Target", child | BS_OWNERDRAW,
        0,0,0,0, g_hConsole, NULL, hInstance, NULL);
    g_edit = CreateWindowExW(0, L"EDIT", L"", child | ES_AUTOHSCROLL,
        0,0,0,0, g_hConsole, NULL, hInstance, NULL);
    if (!g_edit || !g_history || !g_hTargetBtnWnd) { Cleanup(); return 1; }
    HMODULE themes = LoadLibraryW(L"uxtheme.dll");
    if (themes) {
        using SetTheme = HRESULT (WINAPI *)(HWND, LPCWSTR, LPCWSTR);
        auto setTheme = (SetTheme)GetProcAddress(themes, "SetWindowTheme");
        if (setTheme) setTheme(g_history, L"DarkMode_Explorer", NULL);
        FreeLibrary(themes);
    }
    g_font = CreateFontW(-16,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Consolas");
    SendMessageW(g_history, WM_SETFONT, (WPARAM)g_font, FALSE);
    SendMessageW(g_history, EM_SETLIMITTEXT, 1000000, 0);
    SendMessageW(g_edit, WM_SETFONT, (WPARAM)g_font, FALSE);
    SendMessageW(g_edit, EM_SETLIMITTEXT, 4096, 0);
    SendMessageW(g_hTargetBtnWnd, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), FALSE);
    RECT area;
    GetClientRect(g_hConsole, &area);
    SendMessageW(g_hConsole, WM_SIZE, SIZE_RESTORED, MAKELPARAM(area.right, area.bottom));

    // 3. Create hidden message-only window for Tray notifications & menu
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc   = TrayHostWndProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = L"GLUChatTrayHostClass";
    wc.hIcon         = hAppIcon;
    wc.hIconSm       = hAppIconSmall;

    RegisterClassExW(&wc);

    g_hWndHost = CreateWindowExW(
        0,
        L"GLUChatTrayHostClass",
        L"GLUChatHost",
        0, 0, 0, 0, 0,
        HWND_MESSAGE, NULL, hInstance, NULL
    );

    // 4. Setup System Tray Icon
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = g_hWndHost;
    g_nid.uID              = ID_TRAY_ICON;
    g_nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    g_nid.hIcon            = hAppIconSmall;
    wcscpy_s(g_nid.szTip, L"glu");
    g_bTrayActive = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;

    if (!g_hWndHost || !g_bTrayActive || !SetTimer(g_hWndHost, IDT_ENGINE, 25, NULL)) {
        Cleanup();
        return 1;
    }

    if (!PromptForPin(NULL)) {
        // User cancelled initial PIN authentication -> clean exit
        Cleanup();
        return 0;
    }

    try { chat::client.start(); }
    catch (const std::exception& e) {
        MessageBoxW(NULL, chat::wide(e.what()).c_str(), L"GLU", MB_ICONERROR);
        Cleanup();
        return 1;
    }
    ShowConsole(true);

    // 11. Message Loop
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.hwnd == g_edit && msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            SubmitLine();
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    Cleanup();
    return 0;
}

/* ─── Select Target File Dialog (Defaults to Downloads Folder) ──────────── */
void OpenSelectTargetDialog() {
    wchar_t szFile[MAX_PATH * 2] = {0};
    PWSTR pszDownloads = NULL;
    std::wstring initialDir;
    static const KNOWNFOLDERID kDownloadsId = {
        0x374DE290, 0x123F, 0x4565, { 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B }
    };
    if (SUCCEEDED(SHGetKnownFolderPath(kDownloadsId, 0, NULL, &pszDownloads)) && pszDownloads) {
        initialDir = pszDownloads;
        CoTaskMemFree(pszDownloads);
    }

    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hConsole;
    ofn.lpstrFilter = L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = (DWORD)(sizeof(szFile) / sizeof(wchar_t));
    ofn.lpstrInitialDir = initialDir.empty() ? NULL : initialDir.c_str();
    ofn.lpstrTitle = L"Select Target";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameW(&ofn)) {
        try { chat::client.selectTarget(szFile); }
        catch (const std::exception& e) { chat::print(e.what()); }
    }

    if (g_hConsole && IsWindow(g_hConsole)) {
        SetForegroundWindow(g_hConsole);
    }
}

void ShowConsole(bool show) {
    if (!g_hConsole || g_bExiting) return;
    g_bIsLocked = !show;
    if (show) {
        ShowWindow(g_hConsole, IsIconic(g_hConsole) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(g_hConsole);
        SetFocus(g_edit);
    } else {
        ShowWindow(g_hConsole, SW_HIDE);
    }
}

/* ─── Tray Host Window Procedure ─────────────────────────────────────────── */
LRESULT CALLBACK TrayHostWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_TIMER: {
            if (wParam == IDT_ENGINE && !g_bExiting) {
                chat::client.poll();
            }
            return 0;
        }

        case WM_APP_TRAY: {
            if (lParam == WM_LBUTTONDBLCLK) {
                // If locked, prompt for PIN first!
                if (g_bIsLocked) {
                    if (PromptForPin(g_hWndHost)) {
                        ShowConsole(true);
                    }
                } else {
                    ShowConsole(true);
                }
            }
            else if (lParam == WM_RBUTTONUP) {
                POINT pt;
                GetCursorPos(&pt);
                HMENU hMenu = CreatePopupMenu();
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_RESTORE, g_bIsLocked ? L"Unlock Terminal..." : L"Show Terminal");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_HIDE,    L"Lock to Tray");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT,    L"Exit glu");

                SetForegroundWindow(hWnd);
                int cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hWnd, NULL);
                DestroyMenu(hMenu);

                if (cmd == ID_TRAY_RESTORE) {
                    if (g_bIsLocked) {
                        if (PromptForPin(g_hWndHost)) {
                            ShowConsole(true);
                        }
                    } else {
                        ShowConsole(true);
                    }
                } else if (cmd == ID_TRAY_HIDE) {
                    ShowConsole(false);
                } else if (cmd == ID_TRAY_EXIT) {
                    g_bExiting = true;
                    PostQuitMessage(0);
                }
            }
            return 0;
        }

        case WM_CLOSE: {
            g_bExiting = true;
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

/* ─── Tray Notification Balloon ──────────────────────────────────────────── */
void ShowTrayBalloon(const std::wstring& title, const std::wstring& msg) {
    if (!g_bTrayActive) return;

    g_nid.uFlags |= NIF_INFO;
    wcsncpy_s(g_nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(g_nid.szInfo, msg.c_str(), _TRUNCATE);
    g_nid.dwInfoFlags = NIIF_INFO;
    g_nid.uTimeout = 3000;

    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

/* ─── Cleanup ────────────────────────────────────────────────────────────── */
void Cleanup() {
    g_bExiting = true;

    if (g_hPinDialog && IsWindow(g_hPinDialog)) {
        DestroyWindow(g_hPinDialog);
        g_hPinDialog = NULL;
    }

    if (g_hWndHost) {
        KillTimer(g_hWndHost, IDT_ENGINE);
    }
    chat::client.disconnect();

    if (g_bTrayActive) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_bTrayActive = false;
    }

    if (g_hConsole) {
        DestroyWindow(g_hConsole);
        g_hConsole = NULL;
    }
    if (g_font) DeleteObject(g_font);
    if (g_background) DeleteObject(g_background);

    if (g_hSingleMutex) {
        CloseHandle(g_hSingleMutex);
        g_hSingleMutex = NULL;
    }
}
