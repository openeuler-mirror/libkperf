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
 * Author: libkperf team
 * Create: 2026-12-01
 * Description: JVMTI agent that dumps JIT-compiled code symbols into a
 *              perf-<pid>.map file for consumption by linux perf-tools.
 ******************************************************************************/
#include <jvmti.h>
#include <jvmticmlr.h>
#include <jni.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <mutex>
#include <unistd.h>

namespace {

std::mutex gAgentMutex;
FILE* gMapFile = nullptr;
jvmtiEnv* gActiveJvmti = nullptr;
bool gUnfoldInlined = false; // 默认关闭内联展开，仅在首次初始化时确定

// 根据字节码索引 (BCI) 查找对应的源码行号
jint FindLineNumber(jlocation bci, jint entryCount, const jvmtiLineNumberEntry* lineTable) {
    if (!lineTable || entryCount <= 0 || bci < 0) {
        return -1;
    }
    jint matchedLine = -1;
    for (jint i = 0; i < entryCount; ++i) {
        if (bci >= lineTable[i].start_location) {
            matchedLine = lineTable[i].line_number;
        } else {
            break;
        }
    }
    return matchedLine;
}

// 格式化单个方法栈帧，保留原始 JNI 类签名: "Lpkg/Class;::method(Sig) (File.java:Line)"
std::string FormatMethodFrame(jvmtiEnv* jvmti, jmethodID method, jint bci) {
    if (!method) {
        return "UnknownMethod";
    }

    char* methodName = nullptr;
    char* methodSig = nullptr;
    char* classSig = nullptr;
    char* sourceFile = nullptr;
    jclass declaringClass = nullptr;
    jint lineEntryCount = 0;
    jvmtiLineNumberEntry* lineTable = nullptr;

    if (jvmti->GetMethodName(method, &methodName, &methodSig, nullptr) != JVMTI_ERROR_NONE) {
        return "UnknownMethod";
    }

    std::string className = "UnknownClass";
    if (jvmti->GetMethodDeclaringClass(method, &declaringClass) == JVMTI_ERROR_NONE && declaringClass) {
        if (jvmti->GetClassSignature(declaringClass, &classSig, nullptr) == JVMTI_ERROR_NONE && classSig) {
            className = classSig;
        }
        jvmti->GetSourceFileName(declaringClass, &sourceFile);
    }

    jint line = -1;
    if (bci >= 0 && jvmti->GetLineNumberTable(method, &lineEntryCount, &lineTable) == JVMTI_ERROR_NONE) {
        line = FindLineNumber(bci, lineEntryCount, lineTable);
    }

    std::string result = className + "::" + (methodName ? methodName : "unknown");

    if (sourceFile || line > 0) {
        result += "(";
        result += (sourceFile ? sourceFile : "UnknownSource");
        if (line > 0) {
            result += ":" + std::to_string(line);
        }
        result += ")";
    }

    if (lineTable)  jvmti->Deallocate(reinterpret_cast<unsigned char*>(lineTable));
    if (sourceFile) jvmti->Deallocate(reinterpret_cast<unsigned char*>(sourceFile));
    if (methodName) jvmti->Deallocate(reinterpret_cast<unsigned char*>(methodName));
    if (methodSig)  jvmti->Deallocate(reinterpret_cast<unsigned char*>(methodSig));
    if (classSig)   jvmti->Deallocate(reinterpret_cast<unsigned char*>(classSig));

    return result;
}

bool OpenPerfMapFileLocked() {
    if (gMapFile != nullptr) {
        return true;
    }
    char mapPath[64];
    std::snprintf(mapPath, sizeof(mapPath), "/tmp/perf-%d.map", static_cast<int>(getpid()));
    gMapFile = std::fopen(mapPath, "w");
    if (!gMapFile) {
        std::perror("Failed to open perf map file");
        return false;
    }
    std::setvbuf(gMapFile, nullptr, _IOLBF, 0);
    return true;
}

void WriteSymbolLine(uintptr_t startAddr, uintptr_t codeSize, const std::string& symbol) {
    if (startAddr == 0 || codeSize == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(gAgentMutex);
    if (!gMapFile) {
        return;
    }

    std::fprintf(gMapFile, "%lx %lx %s\n",
                 static_cast<unsigned long>(startAddr),
                 static_cast<unsigned long>(codeSize),
                 symbol.c_str());
}

struct CodeRange {
    uintptr_t start;
    uintptr_t end;
    std::string symbol;
};

// 解析 compileInfo 中的内联栈记录 (JVMTI_CMLR_INLINE_INFO)
bool BuildUnfoldedRanges(jvmtiEnv* jvmti,
                         uintptr_t baseAddr,
                         uintptr_t endAddr,
                         const void* compileInfo,
                         std::vector<CodeRange>& outRanges) {
    if (!compileInfo) {
        return false;
    }

    const auto* header = static_cast<const jvmtiCompiledMethodLoadRecordHeader*>(compileInfo);
    const jvmtiCompiledMethodLoadInlineRecord* inlineRec = nullptr;

    while (header != nullptr) {
        if (header->kind == JVMTI_CMLR_INLINE_INFO) {
            inlineRec = reinterpret_cast<const jvmtiCompiledMethodLoadInlineRecord*>(header);
            break;
        }
        header = header->next;
    }

    if (!inlineRec || inlineRec->numpcs <= 0 || !inlineRec->pcinfo) {
        return false;
    }

    outRanges.reserve(inlineRec->numpcs);
    for (jint i = 0; i < inlineRec->numpcs; ++i) {
        const PCStackInfo& pcInfo = inlineRec->pcinfo[i];
        uintptr_t segStart = reinterpret_cast<uintptr_t>(pcInfo.pc);
        uintptr_t segEnd = (i + 1 < inlineRec->numpcs)
                         ? reinterpret_cast<uintptr_t>(inlineRec->pcinfo[i + 1].pc)
                         : endAddr;

        if (segStart < baseAddr) segStart = baseAddr;
        if (segEnd > endAddr) segEnd = endAddr;
        if (segStart >= segEnd) continue;

        std::string unfoldedSym;
        if (pcInfo.numstackframes > 0 && pcInfo.methods && pcInfo.bcis) {
            for (jint frame = pcInfo.numstackframes - 1; frame >= 0; --frame) {
                if (!unfoldedSym.empty()) {
                    unfoldedSym += " -> ";
                }
                unfoldedSym += FormatMethodFrame(jvmti, pcInfo.methods[frame], pcInfo.bcis[frame]);
            }
        }

        if (unfoldedSym.empty()) {
            continue;
        }

        if (!outRanges.empty() && outRanges.back().symbol == unfoldedSym && outRanges.back().end == segStart) {
            outRanges.back().end = segEnd;
        } else {
            outRanges.push_back({segStart, segEnd, std::move(unfoldedSym)});
        }
    }

    return !outRanges.empty();
}

// 回调 1: JIT 编译方法加载（按需支持内联 unfold 与源码行号映射）
void JNICALL OnCompiledMethodLoad(jvmtiEnv* jvmti,
                                  jmethodID method,
                                  jint codeSize,
                                  const void* codeAddr,
                                  jint mapLength,
                                  const jvmtiAddrLocationMap* addrMap,
                                  const void* compileInfo) {
    if (!codeAddr || codeSize <= 0) {
        return;
    }

    uintptr_t baseAddr = reinterpret_cast<uintptr_t>(codeAddr);
    uintptr_t endAddr = baseAddr + static_cast<uintptr_t>(codeSize);
    std::string rootSymbol = FormatMethodFrame(jvmti, method, -1);

    // 1. 仅在开启 unfold 且存在 compileInfo 时展开内联栈
    if (gUnfoldInlined && compileInfo != nullptr) {
        std::vector<CodeRange> unfoldedRanges;
        if (BuildUnfoldedRanges(jvmti, baseAddr, endAddr, compileInfo, unfoldedRanges)) {
            if (unfoldedRanges.front().start > baseAddr) {
                WriteSymbolLine(baseAddr, unfoldedRanges.front().start - baseAddr, rootSymbol);
            }
            for (const auto& range : unfoldedRanges) {
                WriteSymbolLine(range.start, range.end - range.start, range.symbol);
            }
            return;
        }
    }

    // 2. 默认按单层方法地址-行号表拆分
    if (addrMap != nullptr && mapLength > 0) {
        std::vector<CodeRange> lineRanges;
        lineRanges.reserve(mapLength);

        for (jint i = 0; i < mapLength; ++i) {
            uintptr_t segStart = reinterpret_cast<uintptr_t>(addrMap[i].start_address);
            uintptr_t segEnd = (i + 1 < mapLength)
                             ? reinterpret_cast<uintptr_t>(addrMap[i + 1].start_address)
                             : endAddr;
            if (segStart < baseAddr) segStart = baseAddr;
            if (segEnd > endAddr) segEnd = endAddr;
            if (segStart >= segEnd) continue;

            std::string sym = FormatMethodFrame(jvmti, method, static_cast<jint>(addrMap[i].location));
            if (!lineRanges.empty() && lineRanges.back().symbol == sym && lineRanges.back().end == segStart) {
                lineRanges.back().end = segEnd;
            } else {
                lineRanges.push_back({segStart, segEnd, std::move(sym)});
            }
        }

        if (!lineRanges.empty()) {
            if (lineRanges.front().start > baseAddr) {
                WriteSymbolLine(baseAddr, lineRanges.front().start - baseAddr, rootSymbol);
            }
            for (const auto& range : lineRanges) {
                WriteSymbolLine(range.start, range.end - range.start, range.symbol);
            }
            return;
        }
    }

    // 3. 退化为纯方法级输出
    WriteSymbolLine(baseAddr, static_cast<uintptr_t>(codeSize), rootSymbol);
}

// 回调 2: JVM 动态生成代码（如 StubRoutines / Interpreter 片段）
void JNICALL OnDynamicCodeGenerated(jvmtiEnv* jvmti,
                                    const char* name,
                                    const void* address,
                                    jint length) {
    if (!address || length <= 0) {
        return;
    }
    std::string sym = name ? name : "DynamicCode";
    WriteSymbolLine(reinterpret_cast<uintptr_t>(address), static_cast<uintptr_t>(length), sym);
}

bool ParseUnfoldOption(const char* options) {
    if (!options) {
        return false;
    }
    std::string opts(options);
    if (opts.find("nounfold") != std::string::npos) {
        return false;
    }
    return opts.find("unfold") != std::string::npos;
}

jint SetupJvmtiAgent(JavaVM* vm, const char* options, bool isAttach) {
    jvmtiEnv* jvmti = nullptr;

    {
        std::lock_guard<std::mutex> lock(gAgentMutex);

        if (gActiveJvmti != nullptr) {
            jvmti = gActiveJvmti;
            if (gMapFile) {
                std::fclose(gMapFile);
                gMapFile = nullptr;
            }
            if (!OpenPerfMapFileLocked()) {
                return JNI_ERR;
            }
        } else {
            if (vm->GetEnv(reinterpret_cast<void**>(&jvmti), JVMTI_VERSION_1_2) != JNI_OK || !jvmti) {
                std::fprintf(stderr, "Unable to access JVMTI 1.2\n");
                return JNI_ERR;
            }

            gUnfoldInlined = ParseUnfoldOption(options);
            if (!OpenPerfMapFileLocked()) {
                return JNI_ERR;
            }

            jvmtiCapabilities potentialCaps = {};
            jvmti->GetPotentialCapabilities(&potentialCaps);

            jvmtiCapabilities caps = {};
            if (potentialCaps.can_generate_compiled_method_load_events) {
                caps.can_generate_compiled_method_load_events = 1;
            }
            if (potentialCaps.can_get_source_file_name) {
                caps.can_get_source_file_name = 1;
            }
            if (potentialCaps.can_get_line_numbers) {
                caps.can_get_line_numbers = 1;
            }

            if (jvmti->AddCapabilities(&caps) != JVMTI_ERROR_NONE) {
                std::fprintf(stderr, "Failed to add JVMTI capabilities\n");
                return JNI_ERR;
            }

            jvmtiEventCallbacks callbacks = {};
            callbacks.CompiledMethodLoad = &OnCompiledMethodLoad;
            callbacks.DynamicCodeGenerated = &OnDynamicCodeGenerated;
            if (jvmti->SetEventCallbacks(&callbacks, sizeof(callbacks)) != JVMTI_ERROR_NONE) {
                std::fprintf(stderr, "Failed to set JVMTI callbacks\n");
                return JNI_ERR;
            }

            jvmti->SetEventNotificationMode(JVMTI_ENABLE, JVMTI_EVENT_COMPILED_METHOD_LOAD, nullptr);
            jvmti->SetEventNotificationMode(JVMTI_ENABLE, JVMTI_EVENT_DYNAMIC_CODE_GENERATED, nullptr);

            gActiveJvmti = jvmti;
        }
    }

    // 在锁外触发历史事件补全，避免回调写文件时获取 gAgentMutex 产生死锁
    if (isAttach && jvmti != nullptr) {
        jvmti->GenerateEvents(JVMTI_EVENT_COMPILED_METHOD_LOAD);
        jvmti->GenerateEvents(JVMTI_EVENT_DYNAMIC_CODE_GENERATED);
    }

    return JNI_OK;
}

} // namespace

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM* vm, char* options, void* reserved) {
    return SetupJvmtiAgent(vm, options, false);
}

JNIEXPORT jint JNICALL Agent_OnAttach(JavaVM* vm, char* options, void* reserved) {
    return SetupJvmtiAgent(vm, options, true);
}

JNIEXPORT void JNICALL Agent_OnUnload(JavaVM* vm) {
    jvmtiEnv* jvmtiToDispose = nullptr;

    {
        std::lock_guard<std::mutex> lock(gAgentMutex);
        jvmtiToDispose = gActiveJvmti;
        gActiveJvmti = nullptr;

        if (gMapFile) {
            std::fclose(gMapFile);
            gMapFile = nullptr;
        }
    }

    if (jvmtiToDispose != nullptr) {
        jvmtiToDispose->SetEventNotificationMode(JVMTI_DISABLE, JVMTI_EVENT_COMPILED_METHOD_LOAD, nullptr);
        jvmtiToDispose->SetEventNotificationMode(JVMTI_DISABLE, JVMTI_EVENT_DYNAMIC_CODE_GENERATED, nullptr);
        jvmtiToDispose->DisposeEnvironment();
    }
}

extern "C" int perf_map_open() {
    return 0;
}