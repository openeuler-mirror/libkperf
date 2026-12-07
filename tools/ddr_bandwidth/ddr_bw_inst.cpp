#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include "ddr_bw_cli.h"
#include "ddr_bw_types.h"

using namespace std;

using SourceLines = map<unsigned long, vector<string>>;
static const string SOURCE_MARKER = "@@LIBKPERF_SOURCE@@";

static string HexAddress(unsigned long address)
{
    ostringstream out;
    out << "0x" << hex << address;
    return out.str();
}

static bool ReadInstructions(const FuncBwStat& stat, map<unsigned long, string>& instructions,
                             SourceLines* sourceLines = nullptr)
{
    if (stat.functionEnd <= stat.functionAddr || stat.modulePath.empty()) return false;

    const unsigned long endPc = stat.functionPc + (stat.functionEnd - stat.functionAddr);
    // DWARF line tables use ELF addresses; --adjust-vma breaks source lookup
    // on some binutils versions. Read source separately without relocation.
    const unsigned long firstAddress = sourceLines != nullptr ? stat.functionAddr : stat.functionPc;
    const unsigned long endAddress = sourceLines != nullptr ? stat.functionEnd : endPc;
    const string start = "--start-address=" + HexAddress(firstAddress);
    const string stop = "--stop-address=" + HexAddress(endAddress);
    // Relocate both instruction addresses and branch operands to runtime PCs.
    const string adjust = "--adjust-vma=" + HexAddress(stat.functionPc - stat.functionAddr);
    // For container modules, resolve absolute source paths through the same root.
    string prefix = "--prefix=";
    if (!stat.moduleName.empty() && stat.modulePath.size() > stat.moduleName.size() &&
        stat.modulePath.compare(stat.modulePath.size() - stat.moduleName.size(),
                                stat.moduleName.size(), stat.moduleName) == 0) {
        prefix += stat.modulePath.substr(0, stat.modulePath.size() - stat.moduleName.size());
    }
    const string sourceComment = "--source-comment=" + SOURCE_MARKER;
    int fds[2];
    if (pipe(fds) != 0) return false;
    const pid_t child = fork();
    if (child == -1) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (child == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) == -1) _exit(127);
        close(fds[1]);
        // Pass file names as an argument, never through a shell. -z keeps
        // zero-filled instructions in the complete function listing.
        if (sourceLines != nullptr) {
            execlp("objdump", "objdump", "-d", "-z", "-S", "-l", "--no-show-raw-insn",
                   sourceComment.c_str(), prefix.c_str(), start.c_str(), stop.c_str(),
                   "--", stat.modulePath.c_str(), static_cast<char*>(nullptr));
        } else {
            execlp("objdump", "objdump", "-d", "-z", "--no-show-raw-insn",
                   start.c_str(), stop.c_str(), adjust.c_str(), "--", stat.modulePath.c_str(),
                   static_cast<char*>(nullptr));
        }
        _exit(127);
    }

    close(fds[1]);
    FILE* stream = fdopen(fds[0], "r");
    bool readOk = false;
    bool hasSourceText = false;
    vector<string> pendingSource;
    if (stream != nullptr) {
        char* line = nullptr;
        size_t capacity = 0;
        while (getline(&line, &capacity, stream) != -1) {
            if (sourceLines != nullptr) {
                string text(line);
                const size_t last = text.find_last_not_of("\r\n");
                text.resize(last == string::npos ? 0 : last + 1);
                if (text.compare(0, SOURCE_MARKER.size(), SOURCE_MARKER) == 0) {
                    pendingSource.push_back("| " + text.substr(SOURCE_MARKER.size()));
                    hasSourceText = true;
                    continue;
                }
                const size_t colon = text.rfind(':');
                if (colon != string::npos && colon + 1 < text.size() &&
                    text[colon + 1] >= '0' && text[colon + 1] <= '9') {
                    pendingSource.push_back("// " + text);
                    continue;
                }
            }
            char* end = nullptr;
            errno = 0;
            const unsigned long address = strtoul(line, &end, 16);
            if (errno == ERANGE || end == line || *end != ':' ||
                address < firstAddress || address >= endAddress) continue;
            const unsigned long pc = sourceLines != nullptr
                ? stat.functionPc + (address - stat.functionAddr) : address;
            string code(end + 1);
            const size_t first = code.find_first_not_of(" \t\r\n");
            if (first == string::npos) continue;
            code = code.substr(first, code.find_last_not_of(" \t\r\n") - first + 1);
            // Literal tabs would make setw's byte width disagree with terminal columns.
            for (char& character : code) if (character == '\t') character = ' ';
            // objdump may leave dynamic-symbol labels unrelocated; keep the
            // relocated numeric target instead of displaying a wrong symbol.
            const size_t label = code.find(" <");
            if (label != string::npos) code.resize(label);
            instructions[pc] = code;
            if (sourceLines != nullptr && !pendingSource.empty()) {
                (*sourceLines)[pc] = move(pendingSource);
                pendingSource.clear();
            }
        }
        readOk = !ferror(stream);
        free(line);
        fclose(stream);
    } else {
        close(fds[0]);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited == -1 && errno == EINTR);
    if (!readOk || waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        instructions.clear();
        if (sourceLines != nullptr) sourceLines->clear();
        return false;
    }
    return !instructions.empty() && (sourceLines == nullptr || hasSourceText);
}

static void PrintInstructionRate(double value, double scale)
{
    if (value <= 0.0) cout << setw(14) << "-";
    else cout << setw(14) << value / scale;
}

struct SourceRow {
    string file;
    unsigned long line = 0;
    string text;
};

static map<unsigned long, SourceRow> BuildSourceRows(const SourceLines& blocks)
{
    using SourceKey = pair<string, unsigned long>;
    map<SourceKey, string> sourceText;
    map<unsigned long, SourceRow> locations;
    for (const auto& block : blocks) {
        string file;
        unsigned long lastLine = 0;
        vector<string> text;
        auto save = [&]() {
            // objdump's source context ends at the announced DWARF line.
            if (!file.empty() && !text.empty() && lastLine >= text.size()) {
                const unsigned long firstLine = lastLine - text.size() + 1;
                for (size_t i = 0; i < text.size(); ++i) {
                    sourceText.emplace(SourceKey(file, firstLine + i), text[i]);
                }
            }
            text.clear();
        };
        for (const auto& line : block.second) {
            if (line.compare(0, 3, "// ") == 0) {
                save();
                const size_t colon = line.rfind(':');
                file = line.substr(3, colon - 3);
                lastLine = strtoul(line.c_str() + colon + 1, nullptr, 10);
            } else if (line.compare(0, 2, "| ") == 0) {
                text.push_back(line.substr(2));
            }
        }
        save();
        if (!file.empty() && lastLine != 0) locations[block.first] = {file, lastLine, ""};
    }
    map<unsigned long, SourceRow> rows;
    set<SourceKey> shown;
    // Resolve after collecting all text: objdump can announce a line without
    // reprinting its text. Only the first instruction for that file/line gets it.
    for (const auto& location : locations) {
        const SourceKey key(location.second.file, location.second.line);
        const auto text = sourceText.find(key);
        if (text != sourceText.end() && shown.insert(key).second) {
            SourceRow row = location.second;
            row.text = text->second;
            rows.emplace(location.first, move(row));
        }
    }
    return rows;
}

void PrintInstructionTable(const vector<FuncBwStat>& stats, bool calibrated,
                           double durationSec, int topN, bool showSource)
{
    const double scale = calibrated ? BYTES_PER_MIB : 1000000.0;
    const char* unit = calibrated ? "MiB/s" : "Mops/s";
    cout << string(100, '=') << "\n"
         << (calibrated ? "CPU DDR BANDWIDTH BY INSTRUCTION" : "SPE MEMORY OPERATION ESTIMATES BY INSTRUCTION")
         << "\n" << string(100, '=') << "\n";
    int shown = 0;
    for (const auto& stat : stats) {
        if (shown >= topN) break;
        if (stat.totalRate <= 0.0 && stat.readSamples == 0 && stat.writeSamples == 0) continue;
        cout << fixed << setprecision(2)
             << "\nPID: " << stat.pid << "  Function: " << stat.funcName << "\n"
             << "Module: " << stat.moduleName << "\n"
             << (calibrated ? "Read BW: " : "Read loads: ") << stat.readRate / scale
             << "  " << (calibrated ? "Write BW(est*): " : "Stores(est*): ") << stat.writeRate / scale
             << "  Total: " << stat.totalRate / scale << ' ' << unit << "\n\n";

        map<unsigned long, string> instructions;
        if (!ReadInstructions(stat, instructions)) {
            cout << "[Disassembly unavailable: check objdump, the module file and function symbols; "
                    "showing sampled addresses.]\n";
        }
        SourceLines sourceLines;
        map<unsigned long, SourceRow> sourceRows;
        map<string, int> sourceFiles;
        if (showSource) {
            map<unsigned long, string> sourceInstructions;
            if (ReadInstructions(stat, sourceInstructions, &sourceLines)) sourceRows = BuildSourceRows(sourceLines);
            if (sourceRows.empty()) {
                cout << "[Source text unavailable: compile with -g and make the matching source files accessible; "
                        "showing assembly.]\n";
            }
            for (const auto& row : sourceRows) sourceFiles.emplace(row.second.file, 0);
            int fileId = 0;
            for (auto& file : sourceFiles) {
                file.second = ++fileId;
                cout << "Source";
                if (sourceFiles.size() > 1) cout << '[' << file.second << ']';
                cout << ": " << file.first << "\n";
            }
        }
        // Keep every sampled PC visible even when objdump cannot decode it.
        for (const auto& entry : stat.instructions) {
            instructions.emplace(entry.first, "[instruction unavailable]");
        }
        size_t instructionWidth = 32;
        if (showSource) {
            for (const auto& entry : instructions) {
                if (entry.second.size() > instructionWidth) instructionWidth = entry.second.size();
            }
        }
        cout << right << setw(14) << (calibrated ? "Read BW" : "Read loads") << "  "
             << setw(14) << (calibrated ? "Write BW(est*)" : "Stores(est*)") << "  "
             << left << setw(20) << "Address" << "  " << setw(12) << "Offset" << "  ";
        if (showSource) cout << setw(instructionWidth) << "Instruction" << "  Source";
        else cout << "Instruction";
        cout << "\n" << right << setw(14) << (calibrated ? "(MiB/s)" : "(Mops/s)") << "  "
             << setw(14) << (calibrated ? "(MiB/s)" : "(Mops/s)") << "\n\n";
        for (const auto& entry : instructions) {
            double read = 0.0;
            double write = 0.0;
            auto sampled = stat.instructions.find(entry.first);
            if (sampled != stat.instructions.end() && durationSec > 0.0) {
                const auto& inst = sampled->second;
                if (calibrated) {
                    read = inst.attributedReadBytes / durationSec;
                    write = inst.attributedWriteBytes / durationSec;
                } else {
                    if (stat.readSamples > 0) read = stat.readRate * inst.readSamples / stat.readSamples;
                    if (stat.writeSamples > 0) write = stat.writeRate * inst.writeSamples / stat.writeSamples;
                }
            }
            cout << right;
            PrintInstructionRate(read, scale);
            cout << "  ";
            PrintInstructionRate(write, scale);
            const string offset = stat.functionEnd > stat.functionAddr && entry.first >= stat.functionPc
                ? '+' + HexAddress(entry.first - stat.functionPc) : "-";
            cout << "  " << left << setw(20) << HexAddress(entry.first)
                 << "  " << setw(12) << offset << "  ";
            if (showSource) {
                cout << setw(instructionWidth) << entry.second;
                const auto source = sourceRows.find(entry.first);
                if (source != sourceRows.end()) {
                    cout << "  ";
                    if (sourceFiles.size() > 1) cout << '[' << sourceFiles.at(source->second.file) << "] ";
                    cout << source->second.line << " | " << source->second.text;
                }
            } else cout << entry.second;
            cout << "\n";
        }
        ++shown;
    }
    if (shown == 0) cout << "No eligible SPE load/store samples.\n";
    cout << string(100, '-') << "\n";
}
