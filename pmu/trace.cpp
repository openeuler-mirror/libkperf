/******************************************************************************
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * libkperf licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *     http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR
 * PURPOSE.
 * See the Mulan PSL v2 for more details.
 * Author: Xie Jingwei
 * Create: 2026-01-21
 * Description: Implementation of UTrace lifecycle: open, enable/disable, read, free, and close operations
 ******************************************************************************/

#include "pmu.h"
#include "pcerr.h"
#include "pmu_list.h"
#include "elf_scanner.h"
#include "probe_registrar.h"
#include "trace_data_manager.h"
#include "probe_alias_manager.h"
#include "java_trace_manager.h"
#include "java_trace_util.h"
#include "trace_filter_config.h"
#include "trace_log.h"
#include "kernel_trace_manager.h"
#include "common.h"
#include "process_map.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <time.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace KUNPENG_PMU;

extern int CheckAttr(enum PmuTaskType collectType, struct PmuAttr *attr);
extern struct PmuTaskAttr *AssignPmuTaskParam(enum PmuTaskType collectType, struct PmuAttr *attr);
extern void PmuTaskAttrFree(PmuTaskAttr *taskAttr);

struct JvmTraceSession {
    int javaPd = -1;
    int nativePd = -1;
};

struct KernelTraceSession {
    int kernelPd = -1;
    bool kernelOnly = false;
    int64_t windowStartNs = 0;
    int64_t windowEndNs = 0;
};

struct KernelUTraceBlock {
    std::vector<UTraceData> data;
};

static std::unordered_map<int, JvmTraceSession> g_jvmTraceSessions;
static std::unordered_map<int, KernelTraceSession> g_kernelTraceSessions;
static std::unordered_map<UTraceData *, int> g_mergedTraceLens;
static std::unordered_map<int, std::string> g_traceLogSessionIds;

static constexpr unsigned K_VTHREAD_MOUNT_EVENT = 2;
static constexpr unsigned K_VTHREAD_UNMOUNT_EVENT = 3;
static constexpr unsigned K_VTHREAD_MOUNT_DEGRADED_EVENT = 4;
static constexpr unsigned K_VTHREAD_UNMOUNT_DEGRADED_EVENT = 5;
static constexpr uint64_t K_JAVA_VTHREAD_CONTEXT_FLAG = UINT64_C(1) << 63;

static JvmTraceSession *GetJvmTraceSession(int pd)
{
    auto it = g_jvmTraceSessions.find(pd);
    if (it == g_jvmTraceSessions.end()) {
        return nullptr;
    }
    return &it->second;
}

static void EraseJvmTraceSession(int pd)
{
    g_jvmTraceSessions.erase(pd);
}

static KernelTraceSession *GetKernelTraceSession(int pd)
{
    auto it = g_kernelTraceSessions.find(pd);
    if (it == g_kernelTraceSessions.end()) {
        return nullptr;
    }
    return &it->second;
}

static void EraseKernelTraceSession(int pd)
{
    g_kernelTraceSessions.erase(pd);
}

struct UTraceSymbolSplit {
    std::vector<SymbolSource> userSymbols;
    std::vector<std::string> kernelFunctions;
    std::deque<std::string> configuredNativeModules;
    std::deque<std::string> configuredNativeSymbols;
    std::vector<std::string> nativeDiagnostics;
};

static bool IsUnresolvedSymbolSource(const SymbolSource &source)
{
    return source.moduleName == nullptr || source.moduleName[0] == '\0' || source.symbolName == nullptr ||
        source.symbolName[0] == '\0' || std::strcmp(source.symbolName, "UNKNOWN") == 0;
}

static UTraceSymbolSplit SplitUTraceSymbols(const UTraceAttr *attr, const UTraceSymbolFilterConfig &filter)
{
    UTraceSymbolSplit split;
    if (attr == nullptr || attr->symSrc == nullptr) {
        return split;
    }
    UTraceSymbolFilterConfig attrFilter = filter;
    attrFilter.kernelIncludes.clear();
    split.userSymbols.reserve(attr->numSym);
    split.kernelFunctions.reserve(attr->numSym);
    for (unsigned i = 0; i < attr->numSym; ++i) {
        const SymbolSource &source = attr->symSrc[i];
        if (IsUnresolvedSymbolSource(source)) {
            continue;
        }
        if (source.moduleName != nullptr && (std::strcmp(source.moduleName, "[kernel]") == 0 ||
            std::strcmp(source.moduleName, "kernel") == 0 || std::strcmp(source.moduleName, "vmlinux") == 0)) {
            if (IsTraceSymbolAllowed(attrFilter, TraceSymbolDomain::KERNEL, source.moduleName, source.symbolName)) {
                split.kernelFunctions.emplace_back(source.symbolName);
            }
        } else {
            split.userSymbols.emplace_back(source);
        }
    }
    return split;
}

static size_t FilterNativeSymbols(std::vector<SymbolSource> &symbols, const UTraceSymbolFilterConfig &filter)
{
    size_t before = symbols.size();
    symbols.erase(std::remove_if(symbols.begin(), symbols.end(), [&filter](const SymbolSource &source) {
        std::string module = source.moduleName == nullptr ? "" : source.moduleName;
        std::string symbol = source.symbolName == nullptr ? "" : source.symbolName;
        return module == "UNKNOWN" || symbol == "UNKNOWN" ||
            !IsTraceSymbolAllowed(filter, TraceSymbolDomain::NATIVE, module, symbol);}), symbols.end());
    return before - symbols.size();
}

static std::vector<bool> MatchNativeRules(const std::vector<std::string> &rules,
                                          const std::vector<SymbolSource> &symbols)
{
    std::vector<bool> matched(rules.size(), false);
    for (const SymbolSource &source : symbols) {
        std::string module = source.moduleName == nullptr ? "" : source.moduleName;
        std::string symbol = source.symbolName == nullptr ? "" : source.symbolName;
        for (size_t i = 0; i < rules.size(); ++i) {
            if (MatchesTraceSymbolRule(rules[i], module, symbol)) {
                matched[i] = true;
            }
        }
    }
    return matched;
}

static void LogNativeFilterStatus(const UTraceSymbolFilterConfig &filter,
                                  const std::vector<SymbolSource> &symbols)
{
    TraceLog("[trace-native] filter: " + FormatTraceFilterRuleStatus(
        filter.nativeIncludes, filter.nativeExcludes,
        MatchNativeRules(filter.nativeIncludes, symbols),
        MatchNativeRules(filter.nativeExcludes, symbols)) + "\n");
}

static bool IsLiteralNativeIncludeRule(const std::string &rule, std::string &module, std::string &symbol)
{
    size_t separator = rule.rfind("::");
    if (separator == std::string::npos) {
        return false;
    }
    module = rule.substr(0, separator);
    int charLength = 2;
    symbol = rule.substr(separator + charLength);
    return !module.empty() && module.front() == '/' && !symbol.empty() &&
           module.find_first_of("*?[") == std::string::npos && symbol.find_first_of("*?[") == std::string::npos;
}

static bool IsSymbolOnlyNativeIncludeRule(const std::string &rule)
{
    return !rule.empty() && rule.front() != '/' && rule.find_first_of("*?[") == std::string::npos;
}

static std::vector<std::string> ReadTargetExecutableModules(int pid, std::vector<std::string> &diagnostics)
{
    std::string procPrefix = "/proc/" + std::to_string(pid);
    std::ifstream maps(procPrefix + "/maps");
    if (!maps.is_open()) {
        diagnostics.emplace_back(
            "[trace-native] warning: cannot read target process maps for symbol-only includes\n");
        return {};
    }

    std::vector<std::string> modules;
    std::unordered_set<std::string> seen;
    std::string line;
    while (std::getline(maps, line)) {
        std::istringstream fields(line);
        std::string address;
        std::string permissions;
        std::string offset;
        std::string device;
        std::string inode;
        if (!(fields >> address >> permissions >> offset >> device >> inode) ||
            permissions.find('x') == std::string::npos) {
            continue;
        }
        std::string mappedPath;
        std::getline(fields, mappedPath);
        mappedPath = Trim(mappedPath);
        const std::string deletedSuffix = " (deleted)";
        if (mappedPath.empty() || mappedPath.front() != '/' ||
            (mappedPath.size() >= deletedSuffix.size() &&
             mappedPath.compare(mappedPath.size() - deletedSuffix.size(), deletedSuffix.size(), deletedSuffix) == 0)) {
            continue;
        }
        std::string hostPath = procPrefix + "/root" + mappedPath;
        if (seen.insert(hostPath).second) {
            modules.emplace_back(std::move(hostPath));
        }
    }
    return modules;
}

static void AppendConfiguredNativeSymbol(UTraceSymbolSplit &split, const std::string &module, const std::string &symbol)
{
    bool alreadyPresent = std::any_of(split.userSymbols.begin(), split.userSymbols.end(),
        [&module, &symbol](const SymbolSource &source) {
            return source.moduleName != nullptr && source.symbolName != nullptr &&
                   module == source.moduleName && symbol == source.symbolName;
        });
    if (alreadyPresent) {
        return;
    }
    split.configuredNativeModules.emplace_back(module);
    split.configuredNativeSymbols.emplace_back(symbol);
    SymbolSource source = {0};
    source.moduleName = const_cast<char *>(split.configuredNativeModules.back().c_str());
    source.symbolName = const_cast<char *>(split.configuredNativeSymbols.back().c_str());
    split.userSymbols.emplace_back(source);
}

static std::string TargetVisibleModulePath(const std::string &module, int pid)
{
    std::string procRoot = "/proc/" + std::to_string(pid) + "/root";
    if (module.compare(0, procRoot.size(), procRoot) == 0 &&
        module.size() > procRoot.size() && module[procRoot.size()] == '/') {
        return module.substr(procRoot.size());
    }
    return module;
}

static std::string FormatNativeModuleCandidates(const std::vector<std::string> &modules, int pid)
{
    const size_t maxDisplayedModules = 8;
    std::ostringstream output;
    output << "[";
    size_t displayed = std::min(modules.size(), maxDisplayedModules);
    for (size_t i = 0; i < displayed; ++i) {
        if (i != 0) {
            output << ", ";
        }
        output << TargetVisibleModulePath(modules[i], pid);
    }
    if (modules.size() > displayed) {
        output << ", ... (+" << (modules.size() - displayed) << ")";
    }
    output << "]";
    return output.str();
}

static size_t AppendConfiguredNativeSymbols(UTraceSymbolSplit &split,
                                            const UTraceSymbolFilterConfig &filter,
                                            int pid)
{
    size_t appended = 0;
    std::vector<std::string> symbolOnlyRules;
    for (const std::string &rule : filter.nativeIncludes) {
        std::string module;
        std::string symbol;
        if (IsLiteralNativeIncludeRule(rule, module, symbol)) {
            size_t before = split.userSymbols.size();
            AppendConfiguredNativeSymbol(split, module, symbol);
            appended += split.userSymbols.size() - before;
            continue;
        }
        if (IsSymbolOnlyNativeIncludeRule(rule) &&
            std::find(symbolOnlyRules.begin(), symbolOnlyRules.end(), rule) == symbolOnlyRules.end()) {
            symbolOnlyRules.emplace_back(rule);
        }
    }
    if (symbolOnlyRules.empty()) {
        return appended;
    }

    std::vector<std::string> modules = ReadTargetExecutableModules(pid, split.nativeDiagnostics);
    std::unordered_map<std::string, std::vector<std::string>> module2Symbols;
    for (const std::string &module : modules) {
        module2Symbols.emplace(module, symbolOnlyRules);
    }
    auto resolved = ElfScanner::ResolveElfs(module2Symbols, false);
    std::unordered_map<std::string, std::vector<std::string>> symbol2Modules;
    for (const auto &moduleEntry : resolved) {
        for (const ProbePoints &point : moduleEntry.second) {
            symbol2Modules[point.symbolName].emplace_back(moduleEntry.first);
        }
    }

    for (const std::string &symbol : symbolOnlyRules) {
        std::vector<std::string> &matches = symbol2Modules[symbol];
        std::sort(matches.begin(), matches.end());
        matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
        if (matches.size() == 1) {
            size_t before = split.userSymbols.size();
            AppendConfiguredNativeSymbol(split, matches.front(), symbol);
            appended += split.userSymbols.size() - before;
            split.nativeDiagnostics.emplace_back(MakeLogMessage(
                "[trace-native] symbol-only include resolved: ", symbol, " -> ",
                TargetVisibleModulePath(matches.front(), pid), "\n"));
            continue;
        }
        if (matches.empty()) {
            split.nativeDiagnostics.emplace_back(MakeLogMessage(
                "[trace-native] warning: symbol-only include not found: ", symbol, "\n"));
        } else {
            split.nativeDiagnostics.emplace_back(MakeLogMessage(
                "[trace-native] warning: symbol-only include is ambiguous: ", symbol,
                ", modules=", FormatNativeModuleCandidates(matches, pid), "\n"));
        }
    }
    return appended;
}

// KernelTraceManager supplies a timestamp-ordered, paired stream. Select complete
// calls intersecting the window and their observed complete children.
static std::vector<bool> SelectKernelTraceWindow(const KernelTraceData *data, int len,
    int64_t windowStartNs, int64_t windowEndNs)
{
    if (data == nullptr || len <= 0) {
        return {};
    }
    std::vector<bool> keep(static_cast<size_t>(len), false);
    std::vector<bool> paired(static_cast<size_t>(len), false);
    std::unordered_map<int, std::vector<int>> stacksByTid;
    const bool hasWindow = windowStartNs > 0 && windowEndNs >= windowStartNs;
    for (int i = 0; i < len; ++i) {
        auto &stack = stacksByTid[data[i].tid];
        if (!data[i].isRet) {
            stack.push_back(i);
            continue;
        }
        if (stack.empty() || data[stack.back()].address != data[i].address) {
            continue;
        }
        int entry = stack.back();
        stack.pop_back();
        paired[entry] = true;
        paired[i] = true;
        if (!hasWindow || (data[entry].timestamp <= windowEndNs && data[i].timestamp >= windowStartNs)) {
            keep[entry] = true;
            keep[i] = true;
        }
    }
    // A retained parent carries its full observed subtree, even when a child is
    // wholly outside the logical window. Otherwise self-time would be inflated.
    std::unordered_map<int, unsigned> retainedDepthByTid;
    for (int i = 0; i < len; ++i) {
        if (!paired[i]) {
            continue;
        }
        unsigned &depth = retainedDepthByTid[data[i].tid];
        if (!data[i].isRet) {
            keep[i] = keep[i] || depth != 0;
            if (keep[i]) {
                ++depth;
            }
        } else if (depth != 0) {
            keep[i] = true;
            --depth;
        }
    }
    return keep;
}

static void AppendKernelTraceData(KernelUTraceBlock &block, const KernelTraceData *data, int len,
    int64_t windowStartNs, int64_t windowEndNs)
{
    if (data == nullptr || len <= 0) {
        return;
    }
    const std::vector<bool> keep = SelectKernelTraceWindow(data, len, windowStartNs, windowEndNs);
    block.data.reserve(static_cast<size_t>(len));
    for (int i = 0; i < len; ++i) {
        if (!keep[i]) {
            continue;
        }
        unsigned payloadSize = 0;
        void *payload = BuildMethodPayload(data[i].timestamp, static_cast<unsigned long>(data[i].address),
            0, data[i].tid, data[i].cpu, data[i].isRet, data[i].comm, "[kernel]",
            data[i].function == nullptr ? "" : data[i].function, &payloadSize);
        if (payload == nullptr) {
            continue;
        }
        UTraceData event = {0};
        event.format = UTRACE_FMT_METHOD;
        event.size = payloadSize;
        event.payload = payload;
        block.data.emplace_back(event);
    }
}

static int64_t GetMonotonicTimeNs()
{
    struct timespec timestamp = {};
    if (clock_gettime(CLOCK_MONOTONIC, &timestamp) != 0) {
        return 0;
    }
    static constexpr int64_t K_NS_PER_SECOND = 1000000000LL;
    return static_cast<int64_t>(timestamp.tv_sec) * K_NS_PER_SECOND + timestamp.tv_nsec;
}

static bool IsInTraceWindow(const UTraceData &data, int64_t windowStartNs, int64_t windowEndNs)
{
    if (windowStartNs <= 0 || windowEndNs < windowStartNs) {
        return true;
    }
    int64_t ts = UTraceDataTimestamp(&data);
    return ts >= windowStartNs && ts <= windowEndNs;
}

// Payload accessors: UTraceData is now {format, size, payload}; per-field data lives
// in the format-specific payload blob. Non-method records return neutral defaults so
// the thread-name / virtual-thread reconciliation logic naturally skips VT_STAGE events.
static const UTraceMethodPayload *MethodPayload(const UTraceData &data)
{
    if (!UTraceIsMethodFormat(&data) || data.payload == nullptr) {
        return nullptr;
    }
    return static_cast<const UTraceMethodPayload *>(data.payload);
}

static UTraceMethodPayload *MutableMethodPayload(UTraceData &data)
{
    if (!UTraceIsMethodFormat(&data) || data.payload == nullptr) {
        return nullptr;
    }
    return static_cast<UTraceMethodPayload *>(data.payload);
}

static uint64_t TraceDataGPtr(const UTraceData &data)
{
    const UTraceMethodPayload *p = MethodPayload(data);
    return p != nullptr ? p->gPtr : 0;
}

static int TraceDataTid(const UTraceData &data)
{
    const UTraceMethodPayload *p = MethodPayload(data);
    return p != nullptr ? p->tid : 0;
}

static uint32_t TraceDataIsRet(const UTraceData &data)
{
    const UTraceMethodPayload *p = MethodPayload(data);
    return p != nullptr ? p->isRet : 0;
}

static const char *TraceDataComm(const UTraceData &data)
{
    const UTraceMethodPayload *p = MethodPayload(data);
    return p != nullptr ? UTracePayloadStringAt(data.payload, p->commOff) : nullptr;
}

// Replace a method record's comm by rebuilding its self-contained payload blob;
// fixed-region fields and the module/function strings are copied through unchanged.
static bool SetMethodComm(UTraceData &data, const std::string &comm)
{
    UTraceMethodPayload *p = MutableMethodPayload(data);
    if (p == nullptr) {
        return false;
    }
    unsigned newSize = 0;
    void *payload = BuildMethodPayload(p->timestamp, p->addr, p->gPtr, p->tid, p->cpu, p->isRet,
        comm.c_str(), UTracePayloadStringAt(data.payload, p->moduleOff),
        UTracePayloadStringAt(data.payload, p->funcOff), &newSize);
    if (payload == nullptr) {
        return false;
    }
    std::free(data.payload);
    data.payload = payload;
    data.size = newSize;
    return true;
}

static bool IsVirtualThreadTransition(const UTraceData &data)
{
    uint32_t isRet = TraceDataIsRet(data);
    return isRet == K_VTHREAD_MOUNT_EVENT ||
        isRet == K_VTHREAD_UNMOUNT_EVENT ||
        isRet == K_VTHREAD_MOUNT_DEGRADED_EVENT ||
        isRet == K_VTHREAD_UNMOUNT_DEGRADED_EVENT;
}

static bool ShouldMergeTraceData(const UTraceData &data, int64_t windowStartNs, int64_t windowEndNs)
{
    // A mount before the visible trace window establishes the carrier state for
    // kernel/native records inside the window, so transition events are retained
    // internally until context association is complete.
    return IsVirtualThreadTransition(data) || IsInTraceWindow(data, windowStartNs, windowEndNs);
}

static int CountTraceDataForMerge(const UTraceData *data, int len,
    int64_t windowStartNs, int64_t windowEndNs)
{
    if (data == nullptr || len <= 0) {
        return 0;
    }
    return static_cast<int>(std::count_if(data, data + len,
        [windowStartNs, windowEndNs](const UTraceData &event) {
            return ShouldMergeTraceData(event, windowStartNs, windowEndNs);
        }));
}

struct TraceMergeInputStats {
    int nativeInput{0};
    int nativeKept{0};
    int javaInput{0};
    int javaKept{0};
    int kernelInput{0};
    int kernelKept{0};
};

static void LogTraceMergeInput(const TraceMergeInputStats &stats)
{
    TraceLog(MakeLogMessage("[trace] merge input: native=", stats.nativeInput, "/", stats.nativeKept,
        ", java=", stats.javaInput, "/", stats.javaKept,
        ", kernel=", stats.kernelInput, "/", stats.kernelKept, "\n"));
}

static bool IsUsableJavaThreadName(const UTraceData &event)
{
    const char *comm = TraceDataComm(event);
    return TraceDataGPtr(event) == 0 && comm != nullptr && comm[0] != '\0' &&
        std::strcmp(comm, "unknown") != 0 && std::strcmp(comm, "carrier") != 0;
}

static std::unordered_map<int, std::string> BuildJavaThreadNamesByTid(
    const UTraceData *data, int len)
{
    std::unordered_map<int, std::string> names;
    if (data == nullptr || len <= 0) {
        return names;
    }
    for (int i = 0; i < len; ++i) {
        const UTraceData &event = data[i];
        if (!IsUsableJavaThreadName(event)) {
            continue;
        }
        const char *comm = TraceDataComm(event);
        std::string &name = names[TraceDataTid(event)];
        if (std::strlen(comm) > name.size()) {
            name = comm;
        }
    }
    return names;
}

static void PreferJavaThreadName(UTraceData &event,
    const std::unordered_map<int, std::string> &javaThreadNames)
{
    if (TraceDataGPtr(event) != 0) {
        return;
    }
    auto name = javaThreadNames.find(TraceDataTid(event));
    const char *comm = TraceDataComm(event);
    if (name == javaThreadNames.end() ||
        (comm != nullptr && std::strlen(comm) >= name->second.size())) {
        return;
    }
    SetMethodComm(event, name->second);
}

static void AssociateVirtualThreadContext(UTraceData *data, int len)
{
    // Phase 1: retain the best Java-supplied name for each virtual-thread context on each carrier TID
    std::unordered_map<uint64_t, std::unordered_map<int, std::string>> javaCommByContextTid;
    for (int i = 0; i < len; ++i) {
        const UTraceData &event = data[i];
        const char *comm = TraceDataComm(event);
        uint64_t gPtr = TraceDataGPtr(event);
        if ((gPtr & K_JAVA_VTHREAD_CONTEXT_FLAG) == 0 || comm == nullptr || comm[0] == '\0' ||
            std::strcmp(comm, "unknown") == 0 || std::strcmp(comm, "carrier") == 0) {
            continue;
        }
        std::string &contextComm = javaCommByContextTid[gPtr][TraceDataTid(event)];
        if (std::strlen(comm) > contextComm.size()) {
            contextComm = comm;
        }
    }

    // Phase 2: apply mount intervals to native/kernel events that have no context ID
    std::unordered_map<int, uint64_t> mountedByTid;
    for (int i = 0; i < len; ++i) {
        UTraceMethodPayload *p = MutableMethodPayload(data[i]);
        if (p == nullptr) {
            continue;
        }
        if (p->isRet == K_VTHREAD_MOUNT_EVENT || p->isRet == K_VTHREAD_MOUNT_DEGRADED_EVENT) {
            if (p->gPtr != 0) {
                mountedByTid[p->tid] = p->gPtr;
            }
            continue;
        }
        if (p->isRet == K_VTHREAD_UNMOUNT_EVENT || p->isRet == K_VTHREAD_UNMOUNT_DEGRADED_EVENT) {
            auto mounted = mountedByTid.find(p->tid);
            if (mounted != mountedByTid.end() && mounted->second == p->gPtr) {
                mountedByTid.erase(mounted);
            }
            continue;
        }
        if (p->gPtr == 0) {
            auto mounted = mountedByTid.find(p->tid);
            if (mounted != mountedByTid.end()) {
                p->gPtr = mounted->second;
            }
        }
    }

    // Phase 3: propagate the selected name only to events from the same virtual-thread context and carrier TID
    for (int i = 0; i < len; ++i) {
        UTraceData &event = data[i];
        const UTraceMethodPayload *p = MethodPayload(event);
        if (p == nullptr) {
            continue;
        }
        auto context = javaCommByContextTid.find(p->gPtr);
        if (context == javaCommByContextTid.end()) {
            continue;
        }
        auto thread = context->second.find(p->tid);
        const char *comm = UTracePayloadStringAt(event.payload, p->commOff);
        if (thread == context->second.end() ||
            (comm != nullptr && thread->second == comm)) {
            continue;
        }
        SetMethodComm(event, thread->second);
    }
}

static int RemoveVirtualThreadTransitions(UTraceData *data, int len)
{
    int visible = 0;
    for (int i = 0; i < len; ++i) {
        if (IsVirtualThreadTransition(data[i])) {
            FreeTraceDataFields(data[i]);
            continue;
        }
        if (visible != i) {
            data[visible] = data[i];
        }
        visible++;
    }
    return visible;
}

static int FinalizeVirtualThreadContext(UTraceData *data, int len)
{
    if (data == nullptr || len <= 0) {
        return 0;
    }
    AssociateVirtualThreadContext(data, len);
    int visible = RemoveVirtualThreadTransitions(data, len);
    auto merged = g_mergedTraceLens.find(data);
    if (merged != g_mergedTraceLens.end()) {
        merged->second = visible;
    }
    return visible;
}

static UTraceData *MergeTraceData(UTraceData *nativeData, int nativeLen, UTraceData *javaData, int javaLen,
    UTraceData *kernelData = nullptr, int kernelLen = 0, int64_t windowStartNs = 0, int64_t windowEndNs = 0,
    bool keepVirtualThreadTransitions = false, int *mergedLen = nullptr, TraceMergeInputStats *stats = nullptr)
{
    if (mergedLen != nullptr) {
        *mergedLen = 0;
    }
    if ((nativeLen > 0 && nativeData == nullptr) || (javaLen > 0 && javaData == nullptr) ||
        (kernelLen > 0 && kernelData == nullptr)) {
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "Trace data is null while trace length is positive");
        if (mergedLen != nullptr) {
            *mergedLen = -1;
        }
        return nullptr;
    }
    // Java and perf collectors are explicitly enabled/disabled, so their data
    // is already collection-window scoped. Only raw kernel data needs the
    // additional timestamp-window filter.
    int nLen = CountTraceDataForMerge(nativeData, nativeLen, 0, 0);
    int jLen = CountTraceDataForMerge(javaData, javaLen, 0, 0);
    int kLen = CountTraceDataForMerge(kernelData, kernelLen, windowStartNs, windowEndNs);
    int total = nLen + jLen + kLen;
    if (stats != nullptr) {
        stats->nativeInput = nativeLen;
        stats->nativeKept = nLen;
        stats->javaInput = javaLen;
        stats->javaKept = jLen;
        stats->kernelInput = kernelLen;
        stats->kernelKept = kLen;
    }
    if (total <= 0) {
        return nullptr;
    }
    UTraceData *merged = static_cast<UTraceData *>(std::calloc(total, sizeof(UTraceData)));
    if (merged == nullptr) {
        pcerr::New(COMMON_ERR_NOMEM, "calloc merged UTraceData failed");
        if (mergedLen != nullptr) {
            *mergedLen = -1;
        }
        return nullptr;
    }

    // The first merge gets names directly from Java events. The final
    // Java/native/kernel merge receives the already reconciled user events in
    // nativeData, so they carry the same full names forward to kernel events.
    const UTraceData *threadNameData = javaLen > 0 ? javaData : nativeData;
    const int threadNameLen = javaLen > 0 ? javaLen : nativeLen;
    const std::unordered_map<int, std::string> javaThreadNames =
        BuildJavaThreadNamesByTid(threadNameData, threadNameLen);
    int idx = 0;
    for (int i = 0; i < nativeLen; ++i) {
        if (ShouldMergeTraceData(nativeData[i], 0, 0)) {
            merged[idx++] = DeepCopyTraceData(nativeData[i]);
            PreferJavaThreadName(merged[idx - 1], javaThreadNames);
        }
    }
    for (int i = 0; i < javaLen; ++i) {
        if (ShouldMergeTraceData(javaData[i], 0, 0)) {
            merged[idx++] = DeepCopyTraceData(javaData[i]);
        }
    }
    for (int i = 0; i < kernelLen; ++i) {
        if (ShouldMergeTraceData(kernelData[i], windowStartNs, windowEndNs)) {
            merged[idx++] = DeepCopyTraceData(kernelData[i]);
            PreferJavaThreadName(merged[idx - 1], javaThreadNames);
        }
    }
    SortTraceDataByTimestamp(merged, static_cast<size_t>(total));
    AssociateVirtualThreadContext(merged, total);
    int visible = keepVirtualThreadTransitions ? total : RemoveVirtualThreadTransitions(merged, total);
    if (visible <= 0) {
        std::free(merged);
        return nullptr;
    }
    g_mergedTraceLens[merged] = visible;
    if (mergedLen != nullptr) {
        *mergedLen = visible;
    }
    return merged;
}

static bool FreeMergedTraceData(UTraceData *traceData)
{
    auto it = g_mergedTraceLens.find(traceData);
    if (it == g_mergedTraceLens.end()) {
        return false;
    }

    int len = it->second;
    g_mergedTraceLens.erase(it);
    for (int i = 0; i < len; ++i) {
        FreeTraceDataFields(traceData[i]);
    }
    std::free(traceData);
    return true;
}

struct UTraceResourceGuard {
    int pd;
    bool probesInstalled = false;
    bool commit = false;
    int pendingError = SUCCESS;
    std::string pendingErrMsg;

    explicit UTraceResourceGuard(int pdIn) : pd(pdIn) {}

    void SetError(int err, const std::string &msg)
    {
        pendingError = err;
        pendingErrMsg = msg;
    }

    ~UTraceResourceGuard()
    {
        if (commit) {
            return;
        }

        PmuList::GetInstance()->Close(pd);

        if (probesInstalled) {
            ProbeRegistrar::GetInstance().UninstallProbes(pd);
        }

        ProbeRegistrar::GetInstance().EraseProbeEvents(pd);
        TraceDataManager::GetInstance().Erase(pd);
        ProbeAliasManager::GetInstance().Erase(pd);
        EraseJvmTraceSession(pd);

        if (pendingError != SUCCESS) {
            pcerr::New(pendingError, pendingErrMsg);
        }
    }
};

static void CloseNativeBackendPd(int &pd)
{
    if (pd < 0) {
        return;
    }
    int oldPd = pd;
    pd = -1;
    UTraceResourceGuard guard(oldPd);
    guard.probesInstalled = true;
}

static void CloseJavaBackendPd(int &pd)
{
    if (pd < 0) {
        return;
    }
    int oldPd = pd;
    pd = -1;
    JavaTraceManager::GetInstance().Close(oldPd);
    PmuList::GetInstance()->Close(oldPd);
}

struct JvmTraceSessionGuard {
    JvmTraceSession &session;
    bool commit = false;

    explicit JvmTraceSessionGuard(JvmTraceSession &s) : session(s) {}

    ~JvmTraceSessionGuard()
    {
        if (commit) {
            return;
        }
        CloseJavaBackendPd(session.javaPd);
        CloseNativeBackendPd(session.nativePd);
    }
};

static auto GetProbePoints(const UTraceAttr *attr)
    -> std::unordered_map<std::string, std::vector<ProbePoints>>
{
    std::unordered_map<std::string, std::vector<std::string>> module2Symbols;
    for (unsigned i = 0; i < attr->numSym; ++i) {
        const char *module = attr->symSrc[i].moduleName;
        const char *symbol = attr->symSrc[i].symbolName;
        if (module == nullptr || symbol == nullptr ||
            module[0] == '\0' || symbol[0] == '\0') {
            continue;
        }
        module2Symbols[module].emplace_back(symbol);
    }

    auto module2ProbePoints = ElfScanner::ResolveElfs(module2Symbols);
    std::string elfScanFailures = ElfScanner::FormatFailures();
    if (module2ProbePoints.empty()) {
        TraceLog(MakeLogMessage("[trace-native] error: no probe points resolved; failures=", elfScanFailures, "\n"));
        pcerr::New(LIBPERF_ERR_UTRACE_ELF_SCAN_FAILED, "No probe points resolved from ELF modules");
        pcerr::SetWarn(LIBPERF_WARN_UTRACE_ELF_SCAN_FAILED, elfScanFailures);
        return {};
    }
    if (!elfScanFailures.empty()) {
        TraceLog(MakeLogMessage("[trace-native] warning: ELF scan failures: ", elfScanFailures, "\n"));
        pcerr::SetWarn(LIBPERF_WARN_UTRACE_ELF_SCAN_FAILED, elfScanFailures);
    }
    return module2ProbePoints;
}

static void GetEvtList(int pd, std::vector<std::string>& evtListCache, std::vector<char*>& evtPtrList)
{
    const auto &probeEvents = ProbeRegistrar::GetInstance().GetProbeEvents(pd);
    evtListCache.reserve(probeEvents.size());
    evtPtrList.reserve(probeEvents.size());

    for (const auto &probeEvent : probeEvents) {
        evtListCache.emplace_back(probeEvent.groupName + ":" + probeEvent.eventName);
        evtPtrList.push_back(const_cast<char *>(evtListCache.back().c_str()));
    }
}

static int OpenNativeBackend(UTraceAttr *attr, uint32_t samplePeriod)
{
    if (attr == nullptr || attr->symSrc == nullptr || attr->numSym == 0) {
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "Native UTraceAttr symSrc is empty");
        return -1;
    }

    TraceLog("[trace-native] sampling period=" + std::to_string(samplePeriod) + "\n");

    auto module2ProbePoints = GetProbePoints(attr);
    if (module2ProbePoints.empty()) {
        return -1;
    }

    int pd = PmuList::GetInstance()->NewPd();
    if (pd == -1) {
        pcerr::New(LIBPERF_ERR_NO_AVAIL_PD);
        return -1;
    }

    UTraceResourceGuard guard(pd);

    ProbeRegistrar::GetInstance().ConvertToProbeEvents(pd, module2ProbePoints);

    if (!ProbeRegistrar::GetInstance().InstallProbes(pd, attr->fetchG)) {
        guard.SetError(Perrorno(), Perror());
        return -1;
    }

    guard.probesInstalled = true;

    std::vector<std::string> evtListCache;
    std::vector<char *> evtPtrList;
    GetEvtList(pd, evtListCache, evtPtrList);

    PmuAttr pmuAttr = {0};
    pmuAttr.evtList = evtPtrList.data();
    pmuAttr.numEvt = static_cast<unsigned>(evtPtrList.size());
    pmuAttr.pidList = attr->pidList;
    pmuAttr.numPid = attr->numPid;
    pmuAttr.perThread = 1;
    pmuAttr.period = samplePeriod;

    int err = CheckAttr(SAMPLING, &pmuAttr);
    if (err != SUCCESS) {
        guard.SetError(err, Perror());
        return -1;
    }

    std::unique_ptr<PmuTaskAttr, decltype(&PmuTaskAttrFree)> pmuTaskAttrHead(
        AssignPmuTaskParam(SAMPLING, &pmuAttr), PmuTaskAttrFree);
    if (!pmuTaskAttrHead) {
        guard.SetError(Perrorno(), Perror());
        return -1;
    }

    PmuList::GetInstance()->FillPidList(pd, pmuAttr.numPid, pmuAttr.pidList);
    PmuList::GetInstance()->SetSymbolMode(pd, RESOLVE_ELF);
    PmuList::GetInstance()->SetAnalysisStatus(pd, GOING_RESOLVE);

    err = PmuList::GetInstance()->Register(pd, pmuTaskAttrHead.get());
    if (err != SUCCESS) {
        guard.SetError(err, Perror());
        return -1;
    }

    TraceDataManager::GetInstance().SetFetchG(pd, attr->fetchG);

    guard.commit = true;
    return pd;
}

static int OpenJavaBackend(UTraceAttr *attr)
{
    if (attr == nullptr || attr->pidList == nullptr || attr->numPid == 0) {
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "Java UTraceAttr pidList is empty");
        return -1;
    }
    const int jvmPid = GetTgid(attr->pidList[0]);
    if (jvmPid <= 0) {
        pcerr::New(LIBPERF_ERR_INVALID_PID,
            "Cannot resolve JVM process PID from task ID " + std::to_string(attr->pidList[0]));
        return -1;
    }

    int pd = PmuList::GetInstance()->NewPd();
    if (pd == -1) {
        pcerr::New(LIBPERF_ERR_NO_AVAIL_PD);
        return -1;
    }

    // if java symbol list is empty, includeRules will be nullptr
    std::string includeRules = BuildJavaSymSrc(attr);
    int err = JavaTraceManager::GetInstance().Open(pd, jvmPid,
        includeRules.empty() ? nullptr : includeRules.c_str(), attr->vtStage != 0);
    if (err != 0) {
        PmuList::GetInstance()->Close(pd);
        return -1;
    }
    return pd;
}

static void WarnOptionalJvmNativeTraceFailure(int warning, const char *operation,
                                              int error, const std::string &errorMessage)
{
    std::string detail = "Native JVM trace " + std::string(operation) + " failed";
    if (!errorMessage.empty()) {
        detail += ": " + errorMessage;
    } else if (error != SUCCESS) {
        detail += ": error=" + std::to_string(error);
    }
    pcerr::SetWarn(warning, detail);
    TraceLog("[trace-native] warning: " + detail + "; continue with Java trace only\n");
    pcerr::New(SUCCESS);
}

static int UTraceOpenJvm(UTraceAttr *attr, const UTraceSymbolFilterConfig &filter)
{
    SplitTraceAttr split = SplitSymbolsByRegex(attr);
    FilterNativeSymbols(split.nativeSymSrc, filter);
    bool hasNative = !split.nativeSymSrc.empty();
    int pd = PmuList::GetInstance()->NewPd();
    if (pd == -1) {
        pcerr::New(LIBPERF_ERR_NO_AVAIL_PD);
        return -1;
    }

    UTraceResourceGuard parentGuard(pd);
    JvmTraceSession session;
    JvmTraceSessionGuard sessionGuard(session);
    if (hasNative) {
        UTraceAttr nativeAttr = MakeSubAttr(attr, split.nativeSymSrc);
        session.nativePd = OpenNativeBackend(&nativeAttr, filter.nativeSamplePeriod);
        if (session.nativePd < 0) {
            int nativeErr = Perrorno();
            std::string nativeErrMsg = Perror() == nullptr ? "" : Perror();
            session.nativePd = -1;
            WarnOptionalJvmNativeTraceFailure(LIBPERF_WARN_UTRACE_ELF_SCAN_FAILED, "open", nativeErr, nativeErrMsg);
        }
    }
    UTraceAttr javaAttr = MakeSubAttr(attr, split.javaSymSrc);
    session.javaPd = OpenJavaBackend(&javaAttr);
    if (session.javaPd < 0) {
        const std::string error = "OpenJavaBackend failed in JVM trace";
        parentGuard.SetError(LIBPERF_ERR_UTRACE_JAVA_PROCESS_FAILED, error);
        pcerr::New(LIBPERF_ERR_UTRACE_JAVA_PROCESS_FAILED, error);
        return -1;
    }

    PmuList::GetInstance()->FillPidList(pd, attr->numPid, attr->pidList);
    g_jvmTraceSessions[pd] = session;
    sessionGuard.commit = true;
    parentGuard.commit = true;
    return pd;
}

static void WriteTraceLogSessionEnd(const std::string &id, int pd, const char *status)
{
    TraceLog(MakeLogMessage("================ [trace-session] END id=", id, ", pd=", pd,
        ", status=", status, ", time=", TimestampSuffix(), " ================\n\n"));
}

static int CommitTraceLogSession(int pd, const std::string &id)
{
    if (pd >= 0) {
        g_traceLogSessionIds[pd] = id;
    }
    return pd;
}

static std::string KernelTraceFailureDetail(const char *operation, int error, const std::string &errorMessage)
{
    std::string detail = "kernel trace unavailable during " + std::string(operation);
    if (!errorMessage.empty()) {
        detail += ": " + errorMessage;
    } else if (error != SUCCESS) {
        detail += ": error=" + std::to_string(error);
    }
    return detail;
}

static void LogRequiredKernelTraceFailure(const char *operation, int error, const std::string &errorMessage)
{
    TraceLog("[trace-kernel] error: " + KernelTraceFailureDetail(operation, error, errorMessage) + "\n");
}

static void WarnOptionalKernelTraceFailure(const char *operation, int error, const std::string &errorMessage)
{
    std::string detail = KernelTraceFailureDetail(operation, error, errorMessage);
    pcerr::SetWarn(LIBPERF_WARN_UTRACE_KERNEL_FAILED, detail);
    TraceLog("[trace-kernel] warning: " + detail + "; continue with user-space tracing only\n");
    pcerr::New(SUCCESS);
}

static void EndTraceLogSession(int pd, const char *status)
{
    auto it = g_traceLogSessionIds.find(pd);
    std::string id = it == g_traceLogSessionIds.end() ? "unknown" : it->second;
    if (it != g_traceLogSessionIds.end()) {
        g_traceLogSessionIds.erase(it);
    }
    WriteTraceLogSessionEnd(id, pd, status);
}

static int PrepareJavaTrace(int pd)
{
    pcerr::New(SUCCESS);
    JvmTraceSession *session = GetJvmTraceSession(pd);
    if (session == nullptr || session->javaPd < 0) {
        return 0;
    }
    return JavaTraceManager::GetInstance().Prepare(session->javaPd);
}

static void CloseUserTrace(int pd)
{
    pcerr::New(SUCCESS);

    JvmTraceSession *session = GetJvmTraceSession(pd);
    if (session != nullptr) {
        CloseJavaBackendPd(session->javaPd);
        CloseNativeBackendPd(session->nativePd);
        EraseJvmTraceSession(pd);
        UTraceResourceGuard parentGuard(pd);
        parentGuard.probesInstalled = false;
        return;
    }

    UTraceResourceGuard guard(pd);
    guard.probesInstalled = true;
}

int UTraceOpen(struct UTraceAttr *attr)
{
    pcerr::SetWarn(SUCCESS);
    pcerr::New(SUCCESS);
    if (attr == nullptr) {
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "UTraceAttr cannot be null");
        return -1;
    }
    if (attr->pidList == nullptr || attr->numPid == 0) {
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "UTraceAttr pidList cannot be null");
        return -1;
    }
    UTraceSymbolFilterConfig filter = LoadUTraceSymbolFilterConfig(FilterConfigPath());
    if (!filter.valid) {
        pcerr::New(LIBPERF_ERR_INVALID_TRACE_CONF, filter.error);
        return -1;
    }
    SetTraceLogLevel(filter.logLevel);
    UTraceSymbolSplit symbols = SplitUTraceSymbols(attr, filter);
    AppendConfiguredNativeSymbols(symbols, filter, attr->pidList[0]);
    UTraceAttr userAttr = MakeSubAttr(attr, symbols.userSymbols);
    SplitTraceAttr split = SplitSymbolsByRegex(&userAttr);
    bool hasJavaSymbols = !split.javaSymSrc.empty();
    bool hasJavaInclude = !filter.javaIncludes.empty();
    bool hasVtStage = attr->vtStage != 0;
    std::string traceLogSessionId = TimestampSuffix();
    TraceLog(MakeLogMessage("\n======================================= [trace-session] START id=",
        traceLogSessionId, " =======================================\n"));
    TraceLog("[trace] UTraceOpen target pid=" + std::to_string(attr->pidList[0]) + "\n");
    TraceLog(MakeLogMessage("[trace] java trace request: javaSymbols=", hasJavaSymbols ? "true" : "false",
        ", javaInclude=", hasJavaInclude ? "true" : "false", ", vtStage=", hasVtStage ? "true" : "false", "\n"));
    // Any of the three asks for Java-side instrumentation, which only a JVM target can provide.
    bool hasJavaTrace = (hasJavaSymbols || hasJavaInclude || hasVtStage) && IsJvmProcess(attr->pidList[0]);
    if (hasVtStage && !hasJavaTrace) {
        TraceLog("[trace] vtStage is set but the target is not a JVM; "
                 "virtual thread stages are only collected for JVM targets\n");
    }
    if (hasJavaSymbols && !hasJavaTrace) {
        pcerr::New(LIBPERF_ERR_UTRACE_JAVA_PROCESS_FAILED,
            "Java symbols were requested, but target process is not a JVM");
        WriteTraceLogSessionEnd(traceLogSessionId, -1, "open_failed");
        return -1;
    }
    if (!hasJavaTrace) {
        FilterNativeSymbols(symbols.userSymbols, filter);
        userAttr = MakeSubAttr(attr, symbols.userSymbols);
    }
    bool hasUserTrace = !symbols.userSymbols.empty() || hasJavaTrace;
    bool hasKernelTrace = !symbols.kernelFunctions.empty() || !filter.kernelIncludes.empty();
    if (!hasUserTrace && !hasKernelTrace) {
        pcerr::New(LIBPERF_ERR_INVALID_TRACE_CONF, "UTraceAttr symSrc has no symbols allowed by trace_filter.conf");
        WriteTraceLogSessionEnd(traceLogSessionId, -1, "open_failed");
        return -1;
    }

    for (const std::string &diagnostic : symbols.nativeDiagnostics) {
        TraceLog(diagnostic);
    }
    LogNativeFilterStatus(filter, split.nativeSymSrc);
    int userPd = -1;
    if (hasUserTrace) {
        userPd = hasJavaTrace ? UTraceOpenJvm(&userAttr, filter) :
            OpenNativeBackend(&userAttr, filter.nativeSamplePeriod);
        if (userPd < 0) {
            WriteTraceLogSessionEnd(traceLogSessionId, -1, "open_failed");
            return -1;
        }
    }
    if (hasJavaTrace && userPd >= 0 && PrepareJavaTrace(userPd) != 0) {
        int err = Perrorno();
        std::string errMsg = Perror() == nullptr ? "" : Perror();
        CloseUserTrace(userPd);
        if (err != SUCCESS) {
            pcerr::New(err, errMsg);
        }
        WriteTraceLogSessionEnd(traceLogSessionId, -1, "open_failed");
        return -1;
    }

    if (!hasKernelTrace) {
        return CommitTraceLogSession(userPd, traceLogSessionId);
    }

    int kernelPd = KernelTraceManager::GetInstance().Open(attr, symbols.kernelFunctions, filter.kernelIncludes,
        filter.kernelExcludes, filter.kernelFtraceBufferSizeKb, filter.kernelFtraceIrqs);
    if (kernelPd < 0) {
        int err = Perrorno();
        std::string errMsg = Perror() == nullptr ? "" : Perror();
        if (userPd >= 0) {
            WarnOptionalKernelTraceFailure("open", err, errMsg);
            return CommitTraceLogSession(userPd, traceLogSessionId);
        }
        LogRequiredKernelTraceFailure("open", err, errMsg);
        if (err != SUCCESS) {
            pcerr::New(err, errMsg);
        }
        WriteTraceLogSessionEnd(traceLogSessionId, -1, "open_failed");
        return -1;
    }

    int pd = userPd >= 0 ? userPd : kernelPd;
    KernelTraceSession session;
    session.kernelPd = kernelPd;
    session.kernelOnly = userPd < 0;
    g_kernelTraceSessions[pd] = session;
    return CommitTraceLogSession(pd, traceLogSessionId);
}

static int EnableUserTrace(int pd)
{
    pcerr::New(SUCCESS);

    JvmTraceSession *session = GetJvmTraceSession(pd);
    if (session != nullptr) {
        int nativeRet = 0;
        int javaRet = 0;
        if (session->nativePd >= 0) {
            nativeRet = PmuEnable(session->nativePd);
        }
        if (nativeRet != 0) {
            int nativeErr = Perrorno();
            std::string nativeErrMsg = Perror() == nullptr ? "" : Perror();
            CloseNativeBackendPd(session->nativePd);
            WarnOptionalJvmNativeTraceFailure(LIBPERF_WARN_UTRACE_NATIVE_READ_FAILED, "enable", nativeErr, nativeErrMsg);
        }
        if (session->javaPd >= 0) {
            javaRet = JavaTraceManager::GetInstance().Enable(session->javaPd);
        }
        if (javaRet != 0) {
            int javaErr = Perrorno();
            std::string javaErrMsg = Perror() == nullptr ? "" : Perror();
            if (session->nativePd >= 0) {
                PmuDisable(session->nativePd);
            }
            if (javaErr != SUCCESS) {
                pcerr::New(javaErr, javaErrMsg);
            }
            return javaRet;
        }
        return 0;
    }

    return PmuEnable(pd);
}

static int DisableUserTrace(int pd)
{
    pcerr::New(SUCCESS);

    JvmTraceSession *session = GetJvmTraceSession(pd);
    if (session != nullptr) {
        int javaRet = 0;
        int nativeRet = 0;
        int javaErr = SUCCESS;
        std::string javaErrMsg;
        if (session->javaPd >= 0) {
            javaRet = JavaTraceManager::GetInstance().Disable(session->javaPd);
            if (javaRet != 0) {
                javaErr = Perrorno();
                javaErrMsg = Perror() == nullptr ? "" : Perror();
            }
        }
        if (session->nativePd >= 0) {
            nativeRet = PmuDisable(session->nativePd);
        }
        if (nativeRet != 0) {
            int nativeErr = Perrorno();
            std::string nativeErrMsg = Perror() == nullptr ? "" : Perror();
            CloseNativeBackendPd(session->nativePd);
            WarnOptionalJvmNativeTraceFailure(LIBPERF_WARN_UTRACE_NATIVE_READ_FAILED, "disable", nativeErr, nativeErrMsg);
        }
        if (javaRet != 0) {
            if (javaErr != SUCCESS) {
                pcerr::New(javaErr, javaErrMsg);
            }
            return javaRet;
        }
        return 0;
    }

    return PmuDisable(pd);
}

static int ReadUserTrace(int pd, struct UTraceData **traceData, TraceMergeInputStats *stats)
{
    pcerr::New(SUCCESS);
    if (stats != nullptr) {
        *stats = TraceMergeInputStats{};
    }
    if (traceData == nullptr) {
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "UTraceData cannot be null");
        return -1;
    }

    *traceData = nullptr;
    JvmTraceSession *session = GetJvmTraceSession(pd);
    if (session != nullptr) {
        UTraceData *javaData = nullptr;
        UTraceData *nativeData = nullptr;
        int javaLen = 0;
        int nativeLen = 0;
        if (session->javaPd >= 0) {
            int err = JavaTraceManager::GetInstance().Read(session->javaPd, &javaData, &javaLen);
            if (err != 0) {
                return -1;
            }
            if (javaLen < 0) {
                return javaLen;
            }
            if (javaLen > 0 && javaData == nullptr) {
                pcerr::New(LIBPERF_ERR_NULL_POINTER, "Java trace data is null while trace length is positive");
                return -1;
            }
        }

        auto continueWithJavaOnly = [session, &nativeData, &nativeLen](const char *operation, int nativeErr,
                                    const std::string &nativeErrMsg) {
            CloseNativeBackendPd(session->nativePd);
            nativeData = nullptr;
            nativeLen = 0;
            WarnOptionalJvmNativeTraceFailure(LIBPERF_WARN_UTRACE_NATIVE_READ_FAILED, operation, nativeErr, nativeErrMsg);
        };

        if (session->nativePd >= 0) {
            PmuData *pmuData = nullptr;
            int nativePmuLen = PmuRead(session->nativePd, &pmuData);
            if (nativePmuLen < 0) {
                int nativeErr = Perrorno();
                std::string nativeErrMsg = Perror() == nullptr ? "" : Perror();
                continueWithJavaOnly("read", nativeErr, nativeErrMsg);
            } else if (nativePmuLen > 0) {
                if (pmuData == nullptr) {
                    const std::string reason = "Native PMU data is null while trace length is positive";
                    continueWithJavaOnly("read", LIBPERF_ERR_NULL_POINTER, reason);
                } else {
                    nativeData = TraceDataManager::GetInstance().ConvertToTraceData(
                        session->nativePd, pmuData, nativePmuLen, &nativeLen);
                    if (nativeData == nullptr) {
                        PmuDataFree(pmuData);
                        const std::string reason ="Convert native PMU data to UTraceData produced no records";
                        continueWithJavaOnly("read", LIBPERF_ERR_NULL_POINTER, reason);
                    }
                }
            }
        }
        bool keepTransitions = GetKernelTraceSession(pd) != nullptr;
        int mergedLen = 0;
        UTraceData *merged = MergeTraceData(nativeData, nativeLen, javaData, javaLen,
            nullptr, 0, 0, 0, keepTransitions, &mergedLen, stats);
        if (nativeData != nullptr) {
            TraceDataManager::GetInstance().FreeTraceData(nativeData);
        }
        if (javaData != nullptr) {
            JavaTraceManager::GetInstance().FreeData(javaData);
        }
        if (mergedLen < 0) {
            return -1;
        }
        pcerr::New(SUCCESS);
        *traceData = merged;
        return mergedLen;
    }

    PmuData *pmuData = nullptr;
    int len = PmuRead(pd, &pmuData);
    if (len < 0) {
        TraceLog(MakeLogMessage("[trace-native] error: PmuRead failed: error=", Perrorno(), " (", Perror(), ")\n"));
        return len;
    }
    if (len == 0) {
        return 0;
    }
    if (pmuData == nullptr) {
        TraceLog("[trace-native] error: PMU data is null while trace length is positive\n");
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "PMU data is null while trace length is positive");
        return -1;
    }
    int convertedLen = 0;
    UTraceData *data = TraceDataManager::GetInstance().ConvertToTraceData(pd, pmuData, len, &convertedLen);
    if (data == nullptr) {
        PmuDataFree(pmuData);
        TraceLog("[trace-native] error: convert PMU data to UTraceData failed\n");
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "Convert PMU data to UTraceData failed");
        return -1;
    }
    if (stats != nullptr) {
        stats->nativeInput = convertedLen;
        stats->nativeKept = convertedLen;
    }
    *traceData = data;
    return convertedLen;
}

void UTraceDataFree(struct UTraceData *traceData)
{
    if (traceData == nullptr) {
        return;
    }

    if (FreeMergedTraceData(traceData)) {
        return;
    }

    TraceDataManager::GetInstance().FreeTraceData(traceData);
}

int UTraceEnable(int pd)
{
    pcerr::New(SUCCESS);

    KernelTraceSession *kernelSession = GetKernelTraceSession(pd);
    if (kernelSession == nullptr) {
        return EnableUserTrace(pd);
    }
    if (kernelSession->kernelOnly) {
        int ret = KernelTraceManager::GetInstance().Enable(kernelSession->kernelPd);
        if (ret != 0) {
            int error = Perrorno();
            const char *message = Perror();
            LogRequiredKernelTraceFailure("enable", error, message == nullptr ? "" : message);
        } else {
            kernelSession->windowStartNs = GetMonotonicTimeNs();
            kernelSession->windowEndNs = 0;
        }
        return ret;
    }

    // Kernel tracing encloses both user backends, including their enable/disable gaps.
    int kernelRet = KernelTraceManager::GetInstance().Enable(kernelSession->kernelPd);
    if (kernelRet != 0) {
        int err = Perrorno();
        std::string errMsg = Perror() == nullptr ? "" : Perror();
        int kernelPd = kernelSession->kernelPd;
        KernelTraceManager::GetInstance().Close(kernelPd);
        EraseKernelTraceSession(pd);
        WarnOptionalKernelTraceFailure("enable", err, errMsg);
        return EnableUserTrace(pd);
    }
    kernelSession->windowStartNs = GetMonotonicTimeNs();
    kernelSession->windowEndNs = 0;
    int userRet = EnableUserTrace(pd);
    if (userRet != 0) {
        int userErr = Perrorno();
        std::string userErrMsg = Perror() == nullptr ? "" : Perror();
        kernelSession->windowStartNs = 0;
        kernelSession->windowEndNs = 0;
        if (KernelTraceManager::GetInstance().Disable(kernelSession->kernelPd) != 0) {
            KernelTraceManager::GetInstance().Close(kernelSession->kernelPd);
            EraseKernelTraceSession(pd);
        }
        pcerr::New(userErr, userErrMsg);
        return userRet;
    }
    return 0;
}

int UTraceDisable(int pd)
{
    pcerr::New(SUCCESS);

    KernelTraceSession *kernelSession = GetKernelTraceSession(pd);
    if (kernelSession == nullptr) {
        return DisableUserTrace(pd);
    }
    if (kernelSession->kernelOnly) {
        if (kernelSession->windowStartNs > 0) {
            kernelSession->windowEndNs = GetMonotonicTimeNs();
        }
        int ret = KernelTraceManager::GetInstance().Disable(kernelSession->kernelPd);
        if (ret != 0) {
            int error = Perrorno();
            const char *message = Perror();
            LogRequiredKernelTraceFailure("disable", error, message == nullptr ? "" : message);
        }
        return ret;
    }

    int userRet = DisableUserTrace(pd);
    int userErr = Perrorno();
    std::string userErrMsg = Perror() == nullptr ? "" : Perror();
    if (kernelSession->windowStartNs > 0) {
        kernelSession->windowEndNs = GetMonotonicTimeNs();
    }
    int kernelRet = KernelTraceManager::GetInstance().Disable(kernelSession->kernelPd);
    int kernelErr = Perrorno();
    std::string kernelErrMsg = Perror() == nullptr ? "" : Perror();
    if (kernelRet != 0) {
        int kernelPd = kernelSession->kernelPd;
        KernelTraceManager::GetInstance().Close(kernelPd);
        EraseKernelTraceSession(pd);
        WarnOptionalKernelTraceFailure("disable", kernelErr, kernelErrMsg);
        if (userRet != 0 && userErr != SUCCESS) {
            pcerr::New(userErr, userErrMsg);
        }
        return userRet;
    }
    if (userRet != 0 && userErr != SUCCESS) {
        pcerr::New(userErr, userErrMsg);
    }
    return userRet;
}

int UTraceRead(int pd, struct UTraceData **traceData)
{
    pcerr::New(SUCCESS);
    if (traceData == nullptr) {
        pcerr::New(LIBPERF_ERR_NULL_POINTER, "UTraceData cannot be null");
        return -1;
    }
    *traceData = nullptr;

    KernelTraceSession *kernelSession = GetKernelTraceSession(pd);
    TraceMergeInputStats stats;
    if (kernelSession == nullptr) {
        int len = ReadUserTrace(pd, traceData, &stats);
        if (len >= 0) {
            LogTraceMergeInput(stats);
        }
        return len;
    }

    UTraceData *userData = nullptr;
    int userLen = 0;
    if (!kernelSession->kernelOnly) {
        userLen = ReadUserTrace(pd, &userData, &stats);
        if (userLen < 0) {
            return userLen;
        }
    }

    KernelTraceData *kernelData = nullptr;
    int kernelLen = KernelTraceManager::GetInstance().Read(kernelSession->kernelPd, &kernelData);
    if (kernelLen < 0) {
        int kernelErr = Perrorno();
        std::string kernelErrMsg = Perror() == nullptr ? "" : Perror();
        if (kernelSession->kernelOnly) {
            LogRequiredKernelTraceFailure("read", kernelErr, kernelErrMsg);
            return kernelLen;
        }
        int kernelPd = kernelSession->kernelPd;
        KernelTraceManager::GetInstance().Close(kernelPd);
        EraseKernelTraceSession(pd);
        WarnOptionalKernelTraceFailure("read", kernelErr, kernelErrMsg);
        userLen = FinalizeVirtualThreadContext(userData, userLen);
        if (userData != nullptr && userLen == 0) {
            UTraceDataFree(userData);
            userData = nullptr;
        }
        *traceData = userData;
        LogTraceMergeInput(stats);
        return userLen;
    }

    KernelUTraceBlock kernelBlock;
    AppendKernelTraceData(kernelBlock, kernelData, kernelLen,
        kernelSession->windowStartNs, kernelSession->windowEndNs);
    int mergedKernelLen = static_cast<int>(kernelBlock.data.size());
    UTraceData *kernelTraceData = kernelBlock.data.empty() ? nullptr : kernelBlock.data.data();
    int mergedLen = 0;
    TraceMergeInputStats finalStats;
    // Kernel events were selected as whole calls; do not clip individual endpoints again.
    UTraceData *merged = MergeTraceData(userData, userLen, nullptr, 0, kernelTraceData, mergedKernelLen,
        0, 0, false, &mergedLen, &finalStats);
    stats.kernelInput = kernelLen;
    stats.kernelKept = finalStats.kernelKept;

    for (UTraceData &event : kernelBlock.data) {
        FreeTraceDataFields(event);
    }
    kernelBlock.data.clear();

    if (userData != nullptr) {
        UTraceDataFree(userData);
    }
    if (kernelData != nullptr) {
        KernelTraceManager::GetInstance().FreeData(kernelData);
    }
    if (mergedLen < 0) {
        return -1;
    }
    pcerr::New(SUCCESS);
    *traceData = merged;
    LogTraceMergeInput(stats);
    return mergedLen;
}

void UTraceClose(int pd)
{
    pcerr::New(SUCCESS);

    KernelTraceSession *kernelSession = GetKernelTraceSession(pd);
    if (kernelSession == nullptr) {
        CloseUserTrace(pd);
        EndTraceLogSession(pd, "closed");
        return;
    }

    KernelTraceSession session = *kernelSession;
    EraseKernelTraceSession(pd);
    if (session.kernelPd >= 0) {
        KernelTraceManager::GetInstance().Close(session.kernelPd);
    }
    if (!session.kernelOnly) {
        CloseUserTrace(pd);
    }
    EndTraceLogSession(pd, "closed");
}
