#pragma once
// The remote console and remote script debugger (console/telnetConsole.cc
// and console/telnetDebugger.cc): telnetSetParameters opens a password
// protected console on a TCP port, dbgSetParameters opens the debugger's
// port, which a client (Codeweaver, Torsion) drives with the text protocol
// below.
//
//   client -> engine  <password>, CEVAL <line>, BRKSET <file> <line> <clear>
//                     <passCount> <condition>, BRKCLR <file> <line>,
//                     BRKCLRALL, CONTINUE, STEPIN, STEPOVER, STEPOUT,
//                     EVAL <tag> <frame> <expr>, FILELIST, BREAKLIST <file>,
//                     OBJTAGLIST <tag> <frame> <object>
//   engine -> client  PASS Connected./WrongPassword., COUT <line>,
//                     BREAK (<file> <line> <function>)*, RUNNING,
//                     EVALOUT <tag> <value>, FILELISTOUT <files>,
//                     BREAKLISTOUT <file> <n> (<skip> <count>)*,
//                     OBJTAGLISTOUT <tag> (<field> "<value>")*, DBGERR ...
#include "script/remote_link.h"
#include <string>
#include <unordered_map>

struct DSOFile;
struct VMValue;

namespace RemoteDebug {

// telnetSetParameters(port, consolePass, listenPass).
void setTelnetParameters(int port, const std::string& consolePass, const std::string& listenPass, bool localOnly = false);
// dbgSetParameters(port, pass).
void setDebugParameters(int port, const std::string& password, bool localOnly = false);
std::string listenerAddress(Interface protocol);
// Accepts connections, reads commands and runs posted console lines; once
// per main-loop iteration.
void process();

// --- script execution hooks ----------------------------------------------
// Script frames: a function body, or a file or eval executing at top level
// (function empty). vmLocals is a compiled function's local table, which
// EVAL reads and writes.
void pushFrame(const std::string& file, const std::string& function,
               std::unordered_map<std::string, VMValue>* vmLocals = nullptr,
               bool keysHaveSigil = true);
void popFrame();
// A debugger client is connected; statement() has work to do.
bool attached();
// The statement starting at file:line is about to run (a break line).
void statement(const std::string& file, int line);
// Loaded code: a source file, or a compiled file and the source it is for.
void noteSourceFile(const std::string& file);
void noteCompiledFile(const DSOFile* dso, const std::string& file);
void forgetCompiledFile(const DSOFile* dso);
// The source name the debugger shows for a compiled file.
const std::string* compiledFileName(const DSOFile* dso);

} // namespace RemoteDebug
