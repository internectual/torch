#include "platform/windows_compat.h"
#include "script/remote_debug.h"
#include "script/remote_link.h"
#include "script/torquescript.h"
#include "script/script_engine.h"
#include "script/dso_reader.h"
#include "script/console_extras.h"
#include "core/console.h"
#include "core/engine.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <netinet/in.h>
#include <strings.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace RemoteDebug {
namespace {

constexpr int kInvalid = -1;
constexpr size_t kMaxCommand = 4096;   // TelnetDebugger::MaxCommandSize
constexpr size_t kMaxLine = 511;       // TelnetClient::curLine
constexpr size_t kPasswordMax = 32;    // PasswordMaxLength

TorqueScript* script() {
    return ScriptEngine::exists() ? ScriptEngine::instance().ts() : nullptr;
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool usablePassword(const std::string& pass) {
    return !pass.empty() && pass.size() <= kPasswordMax &&
           pass.find_first_of("\r\n\0", 0, 3) == std::string::npos;
}

std::string bindAddress() {
    if (auto* ts = script()) {
        auto address = ts->getGlobal("$Torch::RemoteDebugBind").toString();
        if (!address.empty()) return address;
    }
    return "127.0.0.1";
}

int openListener(int port, const std::string& bindAddress) {
    const int s = torch_socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return kInvalid;
    int one = 1;
    torch_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    if (inet_pton(AF_INET, bindAddress.c_str(), &addr.sin_addr) != 1) {
        Console::instance().printf(LogLevel::Warn, "Invalid remote console bind address: %s", bindAddress.c_str());
        torch_close_socket(s);
        return kInvalid;
    }
    addr.sin_port = htons((uint16_t)port);
    if (bind(s, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(s, 4) != 0) {
        Console::instance().printf(LogLevel::Warn, "Unable to listen on port %d: %s", port, strerror(errno));
        torch_close_socket(s);
        return kInvalid;
    }
    torch_socket_fcntl(s, F_SETFL, torch_socket_fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    return s;
}

// Net::accept: a new non-blocking connection and its dotted address.
int acceptClient(int listener, std::string& address) {
    if (listener == kInvalid) return kInvalid;
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    const int s = torch_accept(listener, (sockaddr*)&addr, &len);
    if (s < 0) return kInvalid;
    torch_socket_fcntl(s, F_SETFL, torch_socket_fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    const uint8_t* ip = (const uint8_t*)&addr.sin_addr.s_addr;
    char text[32];
    snprintf(text, sizeof(text), "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
    address = text;
    return s;
}

// Never block the game or the paused debugger on a slow text client.
constexpr size_t kMaxPendingOutput = 512 * 1024;
std::unordered_map<int, std::string>& pendingOutput() {
    static std::unordered_map<int, std::string> pending;
    return pending;
}
void closeClient(int s) {
    if (s == kInvalid) return;
    pendingOutput().erase(s);
    torch_close_socket(s);
}
bool flushOutput(int s) {
    if (s == kInvalid) return false;
    auto& queues = pendingOutput();
    auto it = queues.find(s);
    if (it == queues.end()) return true;
    auto& pending = it->second;
    const ssize_t n = torch_send(s, pending.data(), pending.size(), MSG_NOSIGNAL);
    if (n > 0) {
        pending.erase(0, static_cast<size_t>(n));
        if (pending.empty()) queues.erase(it);
        return true;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return true;
    queues.erase(it);
    shutdown(s, SHUT_RDWR);
    return false;
}
void sendBytes(int s, const char* data, size_t len) {
    if (s == kInvalid || !len) return;
    auto& pending = pendingOutput()[s];
    if (pending.size() + len > kMaxPendingOutput) {
        pendingOutput().erase(s);
        shutdown(s, SHUT_RDWR);
        return;
    }
    pending.append(data, len);
    flushOutput(s);
}
void sendText(int s, const std::string& text) { sendBytes(s, text.data(), text.size()); }

// recv: >0 bytes, 0 would block, -1 closed or failed.
int receive(int s, char* buffer, size_t size) {
    const ssize_t n = torch_recv(s, buffer, size, 0);
    if (n > 0) return (int)n;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return -1;
}

// Console lines posted by CEVAL and full-access telnet clients run from the
// main loop (Game->postEvent(ConsoleEvent)), never inside a paused script.
std::deque<std::string>& postedLines() {
    static std::deque<std::string> lines;
    return lines;
}

// ---------------------------------------------------------------------------
// TelnetConsole
// ---------------------------------------------------------------------------
struct TelnetClient {
    int socket = kInvalid;
    std::string line;
    std::string address;
    // 0..2 password tries, 3 refused, 4 full access, 5 listen only.
    int state = 0;
};

struct TelnetConsole {
    int port = -1;
    int listener = kInvalid;
    std::string consolePass, listenPass;
    std::vector<TelnetClient> clients;

    std::string address;
    void setParameters(int newPort, const std::string& console, const std::string& listen, bool localOnly) {
        const std::string host = localOnly ? "127.0.0.1" : bindAddress();
        if (listener != kInvalid && port == newPort && address == host &&
            consolePass == console && listenPass == listen) return;
        if (listener != kInvalid) torch_close_socket(listener);
        listener = kInvalid;
        for (const auto& client : clients) if (client.socket != kInvalid) shutdown(client.socket, SHUT_RDWR);
        port = newPort;
        address = host;
        consolePass = usablePassword(console) ? console : "";
        listenPass = usablePassword(listen) ? listen : "";
        if (port > 0 && port <= 65535 && (!consolePass.empty() || !listenPass.empty()))
            listener = openListener(port, address);
    }

    void consoleLine(const char* text) {
        for (const TelnetClient& client : clients) {
            if (client.state != 4 && client.state != 5) continue;
            sendBytes(client.socket, text, strlen(text) + 1);
            sendBytes(client.socket, "\r\n", 2);
        }
    }

    void process() {
        std::string address;
        const int incoming = acceptClient(listener, address);
        if (incoming != kInvalid) {
            Console::instance().printf(LogLevel::Info, "Telnet connection from %s", address.c_str());
            static const char banner[] = "Tribes 2 Telnet\r\n\r\nEnter Password:";
            sendBytes(incoming, banner, sizeof(banner));
            TelnetClient client;
            client.socket = incoming;
            client.address = address;
            clients.insert(clients.begin(), std::move(client));
        }
        for (TelnetClient& client : clients) {
            if (!flushOutput(client.socket)) {
                closeClient(client.socket);
                client.socket = kInvalid;
                continue;
            }
            char received[256];
            const int count = receive(client.socket, received, sizeof(received));
            if (count < 0) { closeClient(client.socket); client.socket = kInvalid; continue; }
            std::string reply;
            for (int i = 0; i < count && client.socket != kInvalid; ++i) {
                const char c = received[i];
                if (c == '\r') continue;
                if (c == '\n') {
                    reply += "\r\n";
                    const std::string line = client.line;
                    client.line.clear();
                    if (client.state == 4) {
                        sendText(client.socket, reply);
                        reply.clear();
                        postedLines().push_back(line);
                        sendText(client.socket, Console::instance().getStringVariable("$Con::Prompt", "% "));
                    } else if (client.state == 5) {
                        sendText(client.socket, reply);
                        reply.clear();
                    } else {
                        ++client.state;
                        if (!consolePass.empty() && line == consolePass) {
                            sendText(client.socket, reply);
                            reply.clear();
                            if (auto* ts = script())
                                ts->callFunction("onTelnetConnect", {VMValue(client.address), VMValue(1)});
                            sendText(client.socket, Console::instance().getStringVariable("$Con::Prompt", "% "));
                            client.state = 4;
                        } else if (!listenPass.empty() && line == listenPass) {
                            sendText(client.socket, reply);
                            reply.clear();
                            if (auto* ts = script())
                                ts->callFunction("onTelnetConnect", {VMValue(client.address), VMValue(2)});
                            sendText(client.socket, "Connected.\r\n");
                            client.state = 5;
                        } else {
                            sendText(client.socket, client.state == 3 ? "Too many tries... cya."
                                                                      : "Nope... try agian.\r\nEnter Password:");
                            if (client.state == 3) { closeClient(client.socket); client.socket = kInvalid; }
                        }
                    }
                } else if (c == '\b' || c == '\x7f') {
                    if (!client.line.empty()) {
                        client.line.pop_back();
                        if (client.state == 4) reply += "\b \b";
                    }
                } else if (client.line.size() < kMaxLine) {
                    client.line += c;
                    // Passwords are not echoed.
                    if (client.state == 4) reply += c;
                }
            }
            if (!reply.empty()) sendText(client.socket, reply);
        }
        clients.erase(std::remove_if(clients.begin(), clients.end(),
                                     [](const TelnetClient& c) { return c.socket == kInvalid; }),
                      clients.end());
    }
};

TelnetConsole& telnet() {
    static TelnetConsole console;
    return console;
}

// ---------------------------------------------------------------------------
// TelnetDebugger
// ---------------------------------------------------------------------------
struct Frame {
    std::string file;
    std::string function;
    int line = 0;
    std::unordered_map<std::string, VMValue>* vmLocals = nullptr;
    bool keysHaveSigil = true;
};

struct Breakpoint {
    int passCount = 0;
    int curCount = 0;
    bool clearOnHit = false;
    std::string condition;
};

struct Debugger {
    enum State { NotConnected, PasswordTry, Connected };

    int port = -1;
    int listener = kInvalid;
    int socket = kInvalid;
    State state = NotConnected;
    std::string password;
    std::string buffer;

    std::vector<Frame> frames;
    std::map<std::pair<std::string, int>, Breakpoint> breakpoints;   // (lower-case file, line)
    bool breakOnNext = false;
    int stackPopBreakIndex = -1;
    bool paused = false;

    // Loaded code blocks, in load order.
    std::vector<std::string> files;
    std::unordered_map<const DSOFile*, std::string> compiled;

    void send(const std::string& text) { sendText(socket, text); }

    void disconnect() {
        closeClient(socket);
        socket = kInvalid;
        state = NotConnected;
        buffer.clear();
        breakpoints.clear();
        paused = false;
        breakOnNext = false;
        stackPopBreakIndex = -1;
    }

    std::string address;
    void setParameters(int newPort, const std::string& pass, bool localOnly) {
        const std::string host = localOnly ? "127.0.0.1" : bindAddress();
        if (listener != kInvalid && port == newPort && address == host && password == pass) return;
        if (listener != kInvalid) torch_close_socket(listener);
        listener = kInvalid;
        disconnect();
        port = newPort;
        address = host;
        password = usablePassword(pass) ? pass : "";
        if (port > 0 && port <= 65535 && !password.empty()) listener = openListener(port, address);
    }

    void consoleLine(const char* text) {
        if (state != Connected) return;
        send("COUT ");
        send(text);
        send("\r\n");
    }

    void process() {
        std::string address;
        const int incoming = acceptClient(listener, address);
        if (incoming != kInvalid && socket == kInvalid) {
            Console::instance().printf(LogLevel::Info, "Debugger connection from %s", address.c_str());
            state = PasswordTry;
            socket = incoming;
        } else if (incoming != kInvalid) {
            torch_close_socket(incoming);
        }
        if (socket == kInvalid) return;
        checkRecv();
        if (socket == kInvalid) breakpoints.clear();
    }

    void checkRecv() {
        if (!flushOutput(socket)) { disconnect(); return; }
        for (int reads = 0; reads < 32; ++reads) {
            // Every complete command in the buffer.
            for (;;) {
                size_t start = 0;
                while (start < buffer.size() && (buffer[start] == 0 || buffer[start] == '\r' || buffer[start] == '\n'))
                    ++start;
                buffer.erase(0, start);
                const size_t end = buffer.find_first_of("\r\n");
                if (end == std::string::npos) break;
                std::string command = buffer.substr(0, end);
                std::replace(command.begin(), command.end(), '\0', '_');
                buffer.erase(0, end + 1);
                processLine(command);
                if (socket == kInvalid) return;
            }
            if (buffer.size() >= kMaxCommand) { disconnect(); return; }
            char chunk[kMaxCommand];
            const int count = receive(socket, chunk, kMaxCommand - buffer.size());
            if (count < 0) { disconnect(); return; }
            if (count == 0) return;
            buffer.append(chunk, (size_t)count);
        }
    }

    static bool scan(const std::string& line, const char* keyword, std::string& rest) {
        const size_t n = strlen(keyword);
        if (line.size() <= n || line.compare(0, n, keyword) != 0 || line[n] != ' ') return false;
        rest = line.substr(n + 1);
        return true;
    }
    // The next whitespace-delimited word of `rest` (sscanf %s / %d).
    static bool word(std::string& rest, std::string& out) {
        size_t start = rest.find_first_not_of(" \t");
        if (start == std::string::npos) return false;
        size_t end = rest.find_first_of(" \t", start);
        out = rest.substr(start, end == std::string::npos ? std::string::npos : end - start);
        rest = end == std::string::npos ? std::string() : rest.substr(end);
        return true;
    }
    static std::string remainder(const std::string& rest) {
        const size_t start = rest.find_first_not_of(" \t");
        return start == std::string::npos ? std::string() : rest.substr(start);
    }

    void processLine(const std::string& line) {
        if (state == PasswordTry) {
            if (line != password) {
                send("PASS WrongPassword.\r\n");
                disconnect();
            } else {
                send("PASS Connected.\r\n");
                state = Connected;
            }
            return;
        }
        std::string rest, a, b, c, d;
        if (scan(line, "CEVAL", rest)) {
            postedLines().push_back(rest);
        } else if (scan(line, "BRKVARSET", rest)) {
            send("addVariableBreakpoint\r\n");
        } else if (scan(line, "BRKVARCLR", rest)) {
            send("removeVariableBreakpoint\r\n");
        } else if (scan(line, "BRKSET", rest) && word(rest, a) && word(rest, b) && word(rest, c) && word(rest, d)) {
            Breakpoint& bp = breakpoints[{lower(a), atoi(b.c_str())}];
            bp.clearOnHit = atoi(c.c_str()) != 0 || strcasecmp(c.c_str(), "true") == 0;
            bp.passCount = atoi(d.c_str());
            bp.curCount = 0;
            bp.condition = remainder(rest);
            if (bp.condition.empty()) bp.condition = "true";
        } else if (scan(line, "BRKCLR", rest) && word(rest, a) && word(rest, b)) {
            breakpoints.erase({lower(a), atoi(b.c_str())});
        } else if (line == "BRKCLRALL") {
            breakpoints.clear();
        } else if (line == "CONTINUE") {
            breakOnNext = false;
            stackPopBreakIndex = -1;
            paused = false;
            send("RUNNING\r\n");
        } else if (line == "STEPIN") {
            breakOnNext = true;
            stackPopBreakIndex = -1;
            paused = false;
            send("RUNNING\r\n");
        } else if (line == "STEPOVER") {
            breakOnNext = true;
            stackPopBreakIndex = (int)frames.size();
            paused = false;
            send("RUNNING\r\n");
        } else if (line == "STEPOUT") {
            breakOnNext = false;
            stackPopBreakIndex = (int)frames.size() - 1;
            if (stackPopBreakIndex == 0) stackPopBreakIndex = -1;
            paused = false;
            send("RUNNING\r\n");
        } else if (scan(line, "EVAL", rest) && word(rest, a) && word(rest, b)) {
            evaluate(a, atoi(b.c_str()), remainder(rest));
        } else if (line == "FILELIST") {
            std::string out = "FILELISTOUT ";
            for (size_t i = 0; i < files.size(); ++i) out += (i ? " " : "") + files[i];
            send(out + "\r\n");
        } else if (scan(line, "BREAKLIST", rest) && word(rest, a)) {
            breakList(a);
        } else if (scan(line, "OBJTAGLIST", rest) && word(rest, a) && word(rest, b)) {
            objectTagList(a, atoi(b.c_str()), remainder(rest));
        } else {
            send("DBGERR Invalid command!\r\n");
        }
    }

    // Runs code in the paused frame: its locals are the script's %locals.
    void run(const std::string& code, int depth = 0) {
        TorqueScript* ts = script();
        if (!ts) return;
        const bool wasPaused = paused;
        paused = true;   // no breaks inside the evaluation
        // Copy the frame metadata before evaluation pushes frames of its own.
        const Frame frame = depth >= 0 && static_cast<size_t>(depth) < frames.size()
            ? frames[frames.size() - 1 - static_cast<size_t>(depth)] : Frame{};
        if (frame.vmLocals) ts->executeWithLocals(code, *frame.vmLocals, frame.keysHaveSigil);
        else ts->execute(code, "eval");
        paused = state == Connected && wasPaused;
    }

    void evaluate(const std::string& tag, int depth, const std::string& expression) {
        run("$dbgResult = \"\"; $dbgResult = " + expression + ";", depth);
        TorqueScript* ts = script();
        std::string value = ts ? ts->getGlobal("$dbgResult").toString() : std::string();
        send("EVALOUT " + tag + " " + (value.empty() ? std::string("\"\"") : value) + "\r\n");
    }

    void breakList(const std::string& file) {
        std::vector<int> lines;
        if (!this->lines(file, lines)) { send("DBGERR No Such file!"); return; }
        // CodeBlock::calcBreakList: runs of consecutive break lines as
        // (lines skipped since the last run, run length) pairs.
        std::vector<int> list;
        int last = -1, run = 0;
        for (int l : lines) {
            if (l == last + 1) ++run;
            else {
                if (run) list.push_back(run);
                list.push_back(l - std::max(0, last) - 1);
                run = 1;
            }
            last = l;
        }
        if (run) list.push_back(run);
        std::string out = "BREAKLISTOUT " + file + " " + std::to_string(list.size() >> 1);
        for (size_t i = 0; i + 1 < list.size(); i += 2)
            out += " " + std::to_string(list[i]) + " " + std::to_string(list[i + 1]);
        send(out + "\r\n");
    }

    bool lines(const std::string& file, std::vector<int>& out) {
        for (const auto& [dso, name] : compiled) {
            if (strcasecmp(name.c_str(), file.c_str()) != 0) continue;
            for (const auto& [line, ip] : dso->lineBreaks) out.push_back((int)line);
            std::sort(out.begin(), out.end());
            out.erase(std::unique(out.begin(), out.end()), out.end());
            return true;
        }
        if (std::none_of(files.begin(), files.end(),
                         [&](const std::string& f) { return strcasecmp(f.c_str(), file.c_str()) == 0; }))
            return false;
        TorqueScript* ts = script();
        if (!ts) return false;
        out = ts->breakLines(file);
        return true;
    }

    // OBJTAGLIST: the object's fields with values, sorted, escaped.
    void objectTagList(const std::string& tag, int depth, const std::string& expression) {
        run("$dbgResult = \"\"; $dbgResult = (" + expression + ").getId();", depth);
        send("OBJTAGLISTOUT " + tag);
        TorqueScript* ts = script();
        ScriptObject* object = ts ? ScriptEngine::instance().findObject(ts->getGlobal("$dbgResult").toString().c_str())
                                  : nullptr;
        if (object) {
            std::vector<std::pair<std::string, std::string>> fields;
            for (const auto& [name, value] : object->fields) {
                std::string text = value.toString();
                if (!text.empty()) fields.emplace_back(name, std::move(text));
            }
            std::sort(fields.begin(), fields.end(),
                      [](const auto& x, const auto& y) { return strcasecmp(x.first.c_str(), y.first.c_str()) < 0; });
            for (const auto& [name, text] : fields) send(" " + name + " \"" + consoleExpandEscape(text) + "\"");
        }
        send("\r\n");
    }

    // TelnetDebugger::breakProcess: report the stack, then serve commands
    // until one resumes execution.
    void breakProcess() {
        paused = true;
        std::string out = "BREAK";
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            out += " " + (it->file.empty() ? std::string("N/A") : it->file) + " " + std::to_string(it->line) + " " +
                   (it->function.empty() ? std::string("N/A") : it->function);
        send(out + "\r\n");
        while (paused) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            checkRecv();
            if (socket == kInvalid) {
                paused = false;
                breakpoints.clear();
                breakOnNext = false;
                stackPopBreakIndex = -1;
                return;
            }
        }
    }

    void statement(const std::string& file, int line) {
        if (paused || state != Connected) return;
        if (breakOnNext) {
            breakOnNext = false;
            breakProcess();
            return;
        }
        auto it = breakpoints.find({lower(file), line});
        if (it == breakpoints.end()) return;
        const auto key = it->first;
        const std::string condition = it->second.condition;
        run("$dbgResult = false; $dbgResult = " + condition + ";");
        TorqueScript* ts = script();
        if (state != Connected || !ts || !ts->getGlobal("$dbgResult").toBool()) return;
        it = breakpoints.find(key);
        if (it == breakpoints.end()) return;
        Breakpoint& bp = it->second;
        if (++bp.curCount < bp.passCount) return;
        bp.curCount = 0;
        if (bp.clearOnHit) breakpoints.erase(it);
        breakProcess();
    }
};

Debugger& debugger() {
    static Debugger d;
    return d;
}

void consoleListener(const char* line) {
    telnet().consoleLine(line);
    debugger().consoleLine(line);
}

void ensureListening() {
    static bool added = false;
    if (added) return;
    added = true;
    Console::instance().addLineListener(&consoleListener);
}

} // namespace

void setTelnetParameters(int port, const std::string& consolePass, const std::string& listenPass, bool localOnly) {
    ensureListening();
    telnet().setParameters(port, consolePass, listenPass, localOnly);
}

void setDebugParameters(int port, const std::string& password, bool localOnly) {
    ensureListening();
    debugger().setParameters(port, password, localOnly);
}

std::string listenerAddress(Interface protocol) {
    if (protocol == Interface::Telnet) {
        const auto& listener = telnet();
        return listener.listener == kInvalid ? "" : listener.address + ":" + std::to_string(listener.port);
    }
    const auto& listener = debugger();
    return listener.listener == kInvalid ? "" : listener.address + ":" + std::to_string(listener.port);
}

void process() {
    telnet().process();
    debugger().process();
    pumpRemoteLinks();
    while (!postedLines().empty()) {
        const std::string line = postedLines().front();
        postedLines().pop_front();
        if (TorqueScript* ts = script()) ts->execute(line, "console");
    }
}

void pushFrame(const std::string& file, const std::string& function,
               std::unordered_map<std::string, VMValue>* vmLocals, bool keysHaveSigil) {
    Debugger& d = debugger();
    d.frames.push_back({file, function, 0, vmLocals, keysHaveSigil});
    if (d.state == Debugger::NotConnected || d.paused) return;
    // TelnetDebugger::pushStackFrame: stepping over a call.
    if (d.breakOnNext && d.stackPopBreakIndex > -1 && (int)d.frames.size() > d.stackPopBreakIndex)
        d.breakOnNext = false;
}

void popFrame() {
    Debugger& d = debugger();
    if (d.state != Debugger::NotConnected && !d.paused && d.stackPopBreakIndex > -1 &&
        (int)d.frames.size() - 1 <= d.stackPopBreakIndex)
        d.breakOnNext = true;
    if (!d.frames.empty()) d.frames.pop_back();
}

bool attached() { return debugger().state == Debugger::Connected; }

void statement(const std::string& file, int line) {
    Debugger& d = debugger();
    if (!d.frames.empty()) {
        d.frames.back().line = line;
        if (d.frames.back().file.empty()) d.frames.back().file = file;
    }
    if (d.state == Debugger::Connected) d.statement(file, line);
}

void noteSourceFile(const std::string& file) {
    auto& files = debugger().files;
    if (std::none_of(files.begin(), files.end(),
                     [&](const std::string& f) { return strcasecmp(f.c_str(), file.c_str()) == 0; }))
        files.push_back(file);
}

void noteCompiledFile(const DSOFile* dso, const std::string& file) {
    debugger().compiled[dso] = file;
    noteSourceFile(file);
}

void forgetCompiledFile(const DSOFile* dso) { debugger().compiled.erase(dso); }

const std::string* compiledFileName(const DSOFile* dso) {
    auto& compiled = debugger().compiled;
    auto it = compiled.find(dso);
    return it == compiled.end() ? nullptr : &it->second;
}

} // namespace RemoteDebug
