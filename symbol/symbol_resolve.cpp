/******************************************************************************
 * Copyright (c) Huawei Technologies Co., Ltd. 2024. All rights reserved.
 * libkperf licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *     http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR
 * PURPOSE.
 * See the Mulan PSL v2 for more details.
 * Author: Mr.Li
 * Create: 2024-04-03
 * Description: Provide a complete set of symbolic analysis tools, perform operations such as
 * module records, address analysis and stack conversion.
 ******************************************************************************/
#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>
#include <cstdbool>
#include <cstdio>
#include <algorithm>
#include <fstream>
#include <climits>
#include <set>
#include <elf.h>
#include <cstring>
#include "pcerr.h"
#include "common.h"
#include "name_resolve.h"
#include "java_symbol.h"
#include "symbol_resolve.h"

using namespace KUNPENG_SYM;
constexpr __u64 MAX_LINE_LENGTH = 1024;
constexpr __u64 MODULE_NAME_LEN = 1024;
constexpr __u64 MAX_LINUX_FILE_NAME = 1024;
constexpr __u64 MAX_LINUX_SYMBOL_LEN = 8192;
constexpr __u64 MAX_LINUX_MODULE_LEN = 1024;
constexpr int ADDR_LEN = 16;
constexpr int MODE_LEN = 5;
constexpr int MAP_LEN = 128;
constexpr int OFFSET_LEN = 16;
constexpr int DEV_LEN = 16;
constexpr int INODE_LEN = 16;
constexpr __u64 KERNEL_START_ADDR = 0xffff000000000000;
constexpr int BINARY_HALF = 2;
constexpr int KERNEL_NAME_LEN = 8;
constexpr int SHA_BIT_SHIFT_LEN = 8;
constexpr int KERNEL_MODULE_LNE = 128;
constexpr int CODE_LINE_RANGE_LEN = 10;
constexpr int HEX_LEN = 16;
constexpr int TO_TAIL_LEN = 2;
constexpr unsigned long USER_MAX_ADDR = 0xffffffff;

const std::string HUGEPAGE = "/anon_hugepage";
const std::string DEV_ZERO = "/dev/zero";
const std::string ANON = "//anon";
const std::string STACK = "[stack";
const std::string SOCKET = "socket:";
const std::string VSYSCALL = "[vsyscall]";
const std::string HEAP = "[heap]";
const std::string VDSO = "[vdso]";
const std::string SYSV = "/sysv";
const std::string VVAR = "[vvar]";
const std::string R_XP = "r-xp";
const std::string SLASH = "/";
const char DASH = '-';
const char EXE_TYPE = 'x';
char* UNKNOWN = "UNKNOWN";
char* KERNEL = "[kernel]";

namespace {
    static inline bool CheckIfFile(const std::string& mapline)
    {
        const std::vector<std::string> patterns = {HUGEPAGE, DEV_ZERO, ANON, STACK, SOCKET, VSYSCALL, HEAP ,VDSO, SYSV, VVAR};
        for (const auto& pattern :patterns) {
            if (mapline.find(pattern) != std::string::npos) {
                return false;
            }
        }
        return  mapline.find(R_XP) != std::string::npos;
    }

    static inline char* InitChar(int len)
    {
        char* str = new char[len + 1];

        if (str == nullptr) {
            return nullptr;
        }
        memset(str, 0, len + 1);
        return str;
    }

    static inline Symbol* InitializeSymbol(unsigned long addr) {
        struct Symbol* symbol = new struct Symbol();
        symbol->module = UNKNOWN;
        symbol->symbolName = UNKNOWN;
        symbol->mangleName = UNKNOWN;
        symbol->fileName = UNKNOWN;
        symbol->mntPoint = nullptr;
        symbol->addr = addr;
        symbol->offset = 0;
        symbol->lineNum = 0;
        symbol->firstLine = 0;
        return symbol;
    }

    static void ReadProcPidMap(std::ifstream& file, std::vector<std::shared_ptr<ModuleMap>>& modVec)
    {
        char line[MAX_LINUX_SYMBOL_LEN];
        char mode[MODE_LEN];
        char offset[OFFSET_LEN];
        char dev[DEV_LEN];
        char inode[INODE_LEN];
        while (file.getline(line, MAX_LINUX_SYMBOL_LEN)) {
            if (!CheckIfFile(line)) {
                continue;
            }
            std::shared_ptr<ModuleMap> data = std::make_shared<ModuleMap>();
            char modNameChar[MAX_LINUX_MODULE_LEN];
            if (sscanf(line, "%lx-%lx %s %s %s %s %s",
                          &data->start, &data->end, mode, offset,dev,
                          inode, modNameChar) != 7) {
                continue;
            }
            data->fileOffset = strtoul(offset, nullptr, HEX_LEN);
            data->moduleName = modNameChar;
            modVec.emplace_back(data);
        }
    }

    static StackAsm* FirstLineMatch(const std::string& line)
    {
        if (line.size() >= TO_TAIL_LEN && line[line.size() - TO_TAIL_LEN] == ':') {
            struct StackAsm* stackAsm = CreateNode<struct StackAsm>();
            stackAsm->funcName = InitChar(MAX_LINE_LENGTH);
            stackAsm->asmCode = nullptr;
            stackAsm->next = nullptr;
            int ret = sscanf(line.c_str(), "%llx %s %*s %*s %llx", &stackAsm->funcStartAddr, stackAsm->funcName,
                               &stackAsm->functFileOffset);
            if (ret == EOF) {
                delete[] stackAsm->funcName;
                stackAsm->funcName = nullptr;
                delete stackAsm;
                stackAsm = nullptr;
                return nullptr;
            }
            return stackAsm;
        }
        return nullptr;
    }

    static bool MatchFileName(const std::string& line, std::string& fileName, unsigned int& lineNum)
    {
        char startStr[MAX_LINE_LENGTH + 1];
        int ret = sscanf(line.c_str(), "%s", startStr);
        if (ret < 0) {
            return false;
        }
        std::string preLine = startStr;
        if (preLine.find(":") + 1 >= preLine.size()) {
            return false;
        }
        std::string lineStr = preLine.substr(preLine.find(":") + 1, preLine.size());
        if (lineStr.empty()) {
            return false;
        }
        if (!SymbolUtils::IsNumber(lineStr)) {
            return false;
        }
        try {
            lineNum = std::atoi(lineStr.c_str());
        } catch (std::exception& err) {
            return false;
        }
        fileName = preLine.substr(0, preLine.find(":"));
        return true;
    }

    static AsmCode* MatchAsmCode(const std::string& line, const std::string& srcFileName, unsigned int lineNum)
    {
        std::string addrStr = line.substr(0, line.find(":"));
        struct AsmCode* asmCode = new AsmCode();
        asmCode->addr = SymbolUtils::SymStoul(addrStr);
        if (asmCode->addr == 0) {
            delete asmCode;
            return nullptr;
        }
        size_t tailLen = line.find("\n") != std::string::npos ? line.find("\n") : strlen(line.c_str());
        char startStr[MAX_LINE_LENGTH + 1];
        int ret = sscanf(line.c_str(), "%*s %s", startStr);
        if (ret == EOF) {
            delete asmCode;
            return nullptr;
        }
        std::string codeStr = line.substr(line.find(startStr) + strlen(startStr), tailLen);
        if (!codeStr.empty()) {
            codeStr.erase(0, codeStr.find_first_not_of(" "));
            codeStr.erase(0, codeStr.find_first_not_of("\t"));
        }
        asmCode->code = InitChar(MAX_LINE_LENGTH);
        strcpy(asmCode->code, codeStr.c_str());
        asmCode->fileName = InitChar(MAX_LINUX_FILE_NAME);
        strcpy(asmCode->fileName, srcFileName.c_str());
        asmCode->lineNum = lineNum;
        return asmCode;
    }

    static inline void FreeStackMap(STACK_MAP& stackMap)
    {
        for (auto& item : stackMap) {
            for (auto& data : item.second) {
                struct Stack* head = data.second;
                FreeList(&head);
            }
        }
    }

    static inline uint64_t HashStack(unsigned long* stack, int nr)
    {
        uint64_t h = 0;
        for (int k = 0; k < nr; k++) {
            h = h * 131 + stack[k];
        }
        return h;
    }

    static inline bool CheckColonSuffix(const std::string& str)
    {
        if (!strstr(str.c_str(), ":")) {
            return false;
        }
        size_t colonIndex = str.find(":");
        if (colonIndex + 1 >= str.size()) {
            return false;
        }
        std::string suffix = str.substr(colonIndex + 1, str.size());
        if (suffix.empty() || suffix.size() == 1) {
            return false;
        }
        return true;
    }

}  // namespace

void SymbolUtils::FreeStackAsm(struct StackAsm** stackAsm)
{
    struct StackAsm* current = *stackAsm;
    struct StackAsm* next;
    while (current != nullptr) {
        next = current->next;
        if (current->asmCode) {
            delete[] current->asmCode->code;
            delete[] current->asmCode->fileName;
            delete current->asmCode;
        }
        delete[] current->funcName;
        delete current;
        current = next;
    }
    *stackAsm = nullptr;
}

bool SymbolUtils::IsFile(const char* fileName)
{
    struct stat st {};
    // 获取文件属性
    if (stat(fileName, &st) != 0) {
        return false;
    }
    return (S_ISREG(st.st_mode)) ? true : false;
}

unsigned long SymbolUtils::SymStoul(const std::string& addrStr)
{
    try {
        return std::stoul(addrStr, nullptr, HEX_LEN);
    } catch (std::invalid_argument& invalidErr) {
        return 0;
    }
}

bool SymbolUtils::IsNumber(const std::string& str)
{
    for (int i = 0; i < str.length(); i++) {
        if (!isdigit(str[i])) {
            return false;
        }
    }
    return true;
}

void SymbolUtils::FreeSymbol(struct Symbol* symbol)
{
    if (symbol) {
        delete symbol;
        symbol = nullptr;
    }
}

#ifndef ELF_LLVM
static inline void ElfInfoRecord(ParserElf& myElf, const elf::section& sec)
{
    for (const auto& sym : sec.as_symtab()) {
        auto& data = sym.get_data();
        if (data.type() != elf::stt::func){
            continue;
        }
        myElf.Emplace(data.value, sym);
    }
}

ELF_SYM* ParserElf::FindSymbol(unsigned long addr)
{
    if (symTab.empty()) {
        return nullptr;
    }
    auto it = symTab.upper_bound(addr);
    if(it == symTab.cbegin()) {
        return nullptr;
    }
    --it;
    if(addr > GetSymEndAddr(&it->second)) {
        return nullptr;
    }
    return &it->second;
}

unsigned long ParserElf::GetSymEndAddr(const ELF_SYM *sym)
{
    auto &data = sym->get_data();
    if (data.size != 0) {
        return data.value + data.size;
    }

    if (data.shnxd == elf::shn::undef || data.shnxd >= elf::shn::loproc) {
        return data.value;
    }

    auto &sec = elf.get_section(static_cast<unsigned>(data.shnxd));
    if (!sec.valid()) {
        return data.value;
    }
    unsigned long secEnd = sec.get_hdr().addr + sec.get_hdr().size;
    auto nextIt = symTab.upper_bound(data.value);
    if (nextIt != symTab.cend() && nextIt->first < secEnd) {
        return nextIt->first;
    }
    return secEnd;
}

void ParserElf::Emplace(unsigned long addr, const ELF_SYM& elfSym)
{
    this->symTab.emplace(addr, elfSym);
}

int SymbolResolve::RecordElf(const char* fileName)
{
    std::string file = fileName;
    elfSafeHandler.tryLock(file);

    if (this->elfMap.find(fileName) != this->elfMap.end()) {
        pcerr::New(0, "success");
        elfSafeHandler.releaseLock(file);
        return 0;
    }

    if (!SymbolUtils::IsFile(fileName)) {
        pcerr::New(LIBSYM_ERR_FILE_NOT_RGE, "libsym detects that the input parameter fileName is not a file");
        elfSafeHandler.releaseLock(file);
        return LIBSYM_ERR_FILE_NOT_RGE;
    }

    /** symbol cache logic should be implemented after this line */
    int fd = open(fileName, O_RDONLY);
    if (fd < 0) {
        pcerr::New(LIBSYM_ERR_OPEN_FILE_FAILED,
                   "libsym can't open file named " + file + " because of " + std::string{strerror(errno)});
        elfSafeHandler.releaseLock(file);
        return LIBSYM_ERR_OPEN_FILE_FAILED;
    }

    try {
        std::shared_ptr<elf::loader> efLoader = elf::create_mmap_loader(fd);
        elf::elf ef(efLoader);
        ParserElf myElf(ef);
        for (const auto& sec : ef.sections()) {
            if (sec.get_hdr().type != elf::sht::symtab && sec.get_hdr().type != elf::sht::dynsym) {
                continue;
            }
            ElfInfoRecord(myElf, sec);
        }
        this->elfMap.emplace(file, myElf);
    } catch (std::exception& error) {
        pcerr::New(LIBSYM_ERR_ELFIN_FOMAT_FAILED, "libsym record elf format error: " + std::string{error.what()});
        elfSafeHandler.releaseLock(file);
        return LIBSYM_ERR_ELFIN_FOMAT_FAILED;
    }

    pcerr::New(0, "success");
    elfSafeHandler.releaseLock(file);
    return 0;
}

void SymbolResolve::SearchElfInfo(ParserElf& myElf, unsigned long addr, struct Symbol* symbol, unsigned long* offset)
{
    ELF_SYM *elfSym = myElf.FindSymbol(addr);
    if (elfSym == nullptr) {
        return;
    }
    symbol->codeMapEndAddr = myElf.GetSymEndAddr(elfSym);
    *offset = addr - elfSym->get_data().value;
    std::string symName = elfSym->get_name();
    symbol->mangleName = GetCharFromStr(symName);
    char *name = CppNamedDemangle(symName.c_str());
    if (name) {
        symbol->symbolName = GetCharFromStr(name);
        free(name);
        name = nullptr;
        return;
    }
    symbol->symbolName = GetCharFromStr(symName);
    return;
}
#endif

int SymbolResolve::RecordModule(int pid, RecordModuleType recordModuleType)
{
    if (pid < 0) {
        pcerr::New(LIBSYM_ERR_PARAM_PID_INVALID, "libsym param process ID must be greater than 0");
        return LIBSYM_ERR_PARAM_PID_INVALID;
    }
    if (this->moduleMap.find(pid) != this->moduleMap.end()) {
        pcerr::New(0, "success");
        return 0;
    }
    std::string mapFile = "/proc/" + std::to_string(pid) + "/maps";
    std::ifstream file(mapFile);
    if (!file.is_open()) {
        pcerr::New(LIBSYM_ERR_OPEN_FILE_FAILED,
                   "libsym can't open file named " + mapFile + " because of " + std::string{strerror(errno)});
        return LIBSYM_ERR_OPEN_FILE_FAILED;
    }
    std::vector<std::shared_ptr<ModuleMap>> modVec;
    ReadProcPidMap(file, modVec);
    std::string mntPoint = GetMntPoint(pid);
    bool hasJava = false;
    for (auto& item : modVec) {
        std::string moduleName = item->moduleName;
        if (!mntPoint.empty()) {
            item->mntPoint = mntPoint;
            moduleName = mntPoint + "/" + moduleName;
        }
        if (strstr(moduleName.c_str(), "libjvm.so")) {
            hasJava = true;
        }
        MyElf myElf(moduleName);
        int ret = myElf.LoadMmap();
        if (ret != SUCCESS) {
            item->isFile = false;
            continue;
        }
        item->isExecFile = myElf.IsExecFile();
        if (!item->isExecFile) {
            item->bias = myElf.GetLoadBias(static_cast<off_t>(item->fileOffset));
        }
#ifndef ELF_LLVM
        this->RecordElf(moduleName.c_str());
#endif
        item->moduleType = recordModuleType;
    }
    if (hasJava) {
        JavaAttachInfo attachInfo;
        int ret = attach_java_process(pid, &attachInfo);
        if (ret == 0) {
            JavaElf javaElf(pid, attachInfo.perfMapPath);
            if (javaElf.Load() == 0) {
                javaElfArr[pid] = javaElf;
            }
        }
    }
    this->moduleMap.insert({pid, modVec});
    pcerr::New(0, "success");
    return 0;
}

int SymbolResolve::UpdateModule(int pid, RecordModuleType recordModuleType)
{
    if (pid < 0) {
        pcerr::New(LIBSYM_ERR_PARAM_PID_INVALID, "libsym param process ID must be greater than 0");
        return LIBSYM_ERR_PARAM_PID_INVALID;
    }
    moduleSafeHandler.tryLock(pid);
    if (this->moduleMap.find(pid) == this->moduleMap.end()) {
        // need to use RecordModule first!
        pcerr::New(SUCCESS);
        moduleSafeHandler.releaseLock(pid);
        return SUCCESS;
    }
    // Get memory maps of pid.
    std::string mapFile = "/proc/" + std::to_string(pid) + "/maps";
    std::ifstream file(mapFile);
    if (!file.is_open()) {
        pcerr::New(LIBSYM_ERR_OPEN_FILE_FAILED,
                   "libsym can't open file named " + mapFile + " because of " + std::string{strerror(errno)});
        moduleSafeHandler.releaseLock(pid);
        return LIBSYM_ERR_OPEN_FILE_FAILED;
    }
    std::vector<std::shared_ptr<ModuleMap>> newModVec;
    ReadProcPidMap(file, newModVec);
    std::string mntPoint = GetMntPoint(pid);
    // Find new dynamic modules.
    auto &oldModVec = moduleMap[pid];
    auto diffModVec = FindDiffMaps(oldModVec, newModVec);
    // Load modules.
    for (auto& item : diffModVec) {
        std::string moduleName = item->moduleName;
        if (!mntPoint.empty()) {
            item->mntPoint = mntPoint;
            moduleName = mntPoint + "/" + moduleName;
        }
        MyElf myElf(moduleName);
        int ret = myElf.LoadMmap();
        if (ret != SUCCESS) {
            item->isFile = false;
            continue;
        }
        item->isExecFile = myElf.IsExecFile();
        item->moduleType = recordModuleType;
#ifndef ELF_LLVM
        this->RecordElf(moduleName.c_str());
#endif
    }
    for (auto& mod : diffModVec) {
        oldModVec.emplace_back(mod);
    }
    std::sort(oldModVec.begin(), oldModVec.end(),
              [](const std::shared_ptr<ModuleMap> &left, const std::shared_ptr<ModuleMap> &right) {
                  return left->start < right->start;
              });
    pcerr::New(SUCCESS);
    moduleSafeHandler.releaseLock(pid);
    return SUCCESS;
}

void SymbolResolve::FreeModule(int pid)
{
    if (pid < 0) {
        return;
    }
    moduleSafeHandler.tryLock(pid);
    auto it = this->moduleMap.find(pid);
    if (it != this->moduleMap.end()) {
        this->moduleMap.erase(it);
    }
    moduleSafeHandler.releaseLock(pid);
    return;
}

void SymbolResolve::Clear()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!this->instance) {
        return;
    }
    for (auto& item : this->symbolMap) {
        for(auto& data : item.second) {
            SymbolUtils::FreeSymbol(data.second);
        }
    }

    for (auto& item: symbolUnmap) {
        SymbolUtils::FreeSymbol(item);
    }
    /**
     * free the memory allocated for stack table
     */
    FreeStackMap(this->stackMap);
    /**
     * free the strdup data
     */
    for (auto& item : strToCharMap) {
        free(item.second);
    }

    Symbolizer.flush();

    delete this->instance;
    this->instance = nullptr;
}

std::shared_ptr<ModuleMap> SymbolResolve::AddrToModule(
        std::vector<std::shared_ptr<ModuleMap>>& processModule, unsigned long addr)
{
    ssize_t start = 0;
    ssize_t end = processModule.size() - 1;
    ssize_t mid;
    unsigned long symAddr;

    while (start < end) {
        mid = start + (end - start + 1) / BINARY_HALF;
        symAddr = processModule[mid]->start;
        if (symAddr <= addr) {
            start = mid;
        } else {
            end = mid - 1;
        }
    }

    if (start == end && processModule[start]->start <= addr) {
        return processModule[start];
    }

    pcerr::New(LIBSYM_ERR_MAP_ADDR_MODULE_FAILED, "libsym addr can't find module");
    return nullptr;
}

struct Stack* SymbolResolve::StackToHash(int pid, unsigned long* stack, int nr)
{
    auto stackPidIt = this->stackMap.find(pid);
    if (stackPidIt == this->stackMap.end()) {
        this->stackMap[pid] = {};
        stackPidIt = this->stackMap.find(pid);
    }
    auto& stackMapRef = stackPidIt->second;
    uint64_t stackId = HashStack(stack, nr);
    auto stackIt = stackMapRef.find(stackId);
    if (stackIt != stackMapRef.end()) {
        struct Stack* p = stackIt->second;
        int i = nr - 1;
        while(p && i >=0) {
            if (p->symbol->addr != stack[i]) {
                break;
            }
            p = p->next;
            i--;
        }
        if (p == nullptr && i < 0) {
            return stackIt->second; 
        }
    }

    struct Stack* head = nullptr;
    for (int i = nr - 1; i >= 0; i--) {
        struct Stack* current = CreateNode<struct Stack>();
        auto symbol = this->MapAddr(pid, stack[i]);
        if (symbol != nullptr) {
            current->symbol = symbol;
        } else {
            current->symbol = InitializeSymbol(stack[i]);
            symbolUnmap.emplace_back(current->symbol);
        }
        AddDoubleLinkedTail<struct Stack>(&head, &current);
    }

    stackMapRef[stackId] = head;
    pcerr::New(0, "success");
    return head;
}

struct Symbol* SymbolResolve::MapKernelAddr(unsigned long addr)
{
    auto it = this->ksymArray.upper_bound(addr);
    if (it == this->ksymArray.cbegin()) {
        pcerr::New(LIBSYM_ERR_MAP_KERNAL_ADDR_FAILED, "libsym cannot find the corresponding kernel address");
        return nullptr;
    }
    --it;
    return it->second.get();
}

char* SymbolResolve::GetCharFromStr(const std::string& str) 
{
    if (strToCharMap.find(str) == strToCharMap.end()) {
        char* data = strdup(str.c_str());
        strToCharMap[str] = data;
    }
    return strToCharMap[str];
}

struct Symbol* SymbolResolve::MapUserAddr(int pid, unsigned long addr)
{
    auto moduleIt = this->moduleMap.find(pid);
    if (moduleIt == this->moduleMap.end()) {
        pcerr::New(LIBSYM_ERR_NOT_FIND_PID, "The libsym process ID " + std::to_string(pid) + " cannot be found.");
        return nullptr;
    }

    symSafeHandler.tryLock(pid);
    auto symPidIt = this->symbolMap.find(pid);
    if (symPidIt == this->symbolMap.end()) {
        this->symbolMap[pid] = {};
        symPidIt = this->symbolMap.find(pid);
    }
    symSafeHandler.releaseLock(pid);
    auto& symMap = symPidIt->second;
    auto it = symMap.find(addr);
    if (it != symMap.end()) {
        return it->second;
    }

    auto javaIt = javaElfArr.find(pid);
    if (javaIt != javaElfArr.end()) {
        JavaEntry entry;
        int javaRet = javaIt->second.FindElf(addr, entry);
        if (javaRet == 0) {
            struct Symbol* symbol = InitializeSymbol(addr);
            symbol->codeMapAddr = addr;
            symbol->offset = addr - entry.start;
            symbol->codeMapEndAddr = entry.end;
            symbol->symbolName = GetCharFromStr(entry.symbolName);
            symbol->mangleName = GetCharFromStr(entry.symbolName);
            symbol->fileName = GetCharFromStr(entry.fileName);
            symbol->lineNum = entry.line;
            symMap.insert({addr, symbol});
            pcerr::New(0, "success");
            return symbol;
        }
    }

    std::shared_ptr<ModuleMap> module = this->AddrToModule(moduleIt->second, addr);
    if (!module) {
        return nullptr;
    }
    /**
     * Try to search elf data first
     */
    struct Symbol* symbol = InitializeSymbol(addr);
    symbol->module = GetCharFromStr(module->moduleName);
    if (!module->isFile) {
        pcerr::New(0, "success");
        return symbol;
    }
    unsigned long addrToSearch = addr;
    if (!module->isExecFile) {
        // /proc/<pid>/maps provides mapping address and file offset. ELF symbols are
        // relative to the image base, not the individual mapping (notably on x86_64).
        addrToSearch = addrToSearch - module->start + module->fileOffset + module->bias;
    }

    std::string moduleName = module->moduleName;
    if (!module->mntPoint.empty()) {
        symbol->mntPoint = GetCharFromStr(module->mntPoint);
        moduleName = module->mntPoint + "/" + module->moduleName;
    }

#ifndef ELF_LLVM
    if (this->elfMap.find(moduleName) != this->elfMap.end()) {
        ParserElf& myElf = this->elfMap.at(moduleName);
        this->SearchElfInfo(myElf, addrToSearch, symbol, &symbol->offset);
        if (symbol->symbolName == UNKNOWN) {
            auto ResOrErr = Symbolizer.getPLTCode(moduleName, addrToSearch);
            if (ResOrErr && ResOrErr->FileName == ".plt") {
                symbol->symbolName = GetCharFromStr(ResOrErr->FunctionName);
                symbol->mangleName = GetCharFromStr(ResOrErr->MangleName);
                symbol->offset = ResOrErr->Offset;
                symbol->codeMapEndAddr = ResOrErr->CodeEndAddr;
            }
        }
    }

    if (module->moduleType == RecordModuleType::RECORD_ALL) {
        auto ResOrErr = Symbolizer.symbolizeCode(moduleName, addrToSearch);
        if (ResOrErr->FileName != "<invalid>") {
            symbol->lineNum = ResOrErr->Line;
            symbol->fileName = GetCharFromStr(ResOrErr->FileName);
            symbol->firstLine = ResOrErr->StartLine;
        }

        if (symbol->symbolName == UNKNOWN && ResOrErr->FunctionName != "<invalid>") {
            symbol->symbolName = GetCharFromStr(ResOrErr->FunctionName);
            symbol->mangleName = GetCharFromStr(ResOrErr->MangleName);
            symbol->offset = ResOrErr->Offset;
            symbol->codeMapEndAddr = ResOrErr->CodeEndAddr;
        }
    }
#else
    auto ResOrErr = Symbolizer.symbolizeCode(moduleName, addrToSearch);
    if (ResOrErr) {
        if (module->moduleType == RecordModuleType::RECORD_ALL) {
            if (ResOrErr->FileName != "<invalid>") {
                symbol->lineNum = ResOrErr->Line;
                symbol->fileName = GetCharFromStr(ResOrErr->FileName);
                symbol->firstLine = ResOrErr->StartLine;
            }
        }
      
        if (ResOrErr->FunctionName != "<invalid>") {
            symbol->symbolName = GetCharFromStr(ResOrErr->FunctionName);
            symbol->mangleName = GetCharFromStr(ResOrErr->MangleName);
            symbol->offset = ResOrErr->Offset;
            symbol->codeMapEndAddr = ResOrErr->CodeEndAddr;
        }
    }
#endif
    symbol->codeMapAddr = addrToSearch;
    symMap.insert({addr, symbol});
    pcerr::New(0, "success");
    return symbol;
}

int JavaElf::Load() {
    if (!hasLoad) {
        std::string path = perfMapPath.empty() ? "/tmp/perf-" + std::to_string(pid) + ".map" : perfMapPath;
        
        std::ifstream fileTmp(path.c_str());
        if (!fileTmp.is_open()) {
            (void)std::remove(path.c_str());
            return -1;
        }
        std::string line;
        while(getline(fileTmp, line)) {
            char name[MAX_LINUX_SYMBOL_LEN];
            unsigned long addr;
            unsigned long size;
            if (sscanf(line.c_str(), "%llx %llx %s %*s", &addr, &size, name) == EOF) {
                continue;
            }
            std::string symbolName;
            std::string fileName = UNKNOWN;
            int lineNum = 0;
            std::string symName = {name};
            size_t index = symName.find('(');
            if (index != std::string::npos) {
                symbolName = symName.substr(0, index);
                size_t lastIndex = symName.find(')');
                std::string lineStr = symName.substr(index + 1, lastIndex - index);
                auto vec = SplitStringByDelimiter(lineStr, ':');
                if (!vec.empty() && vec.size() == 2) {
                    fileName = vec[0];
                    ConvertStrToInt(vec[1], lineNum);
                }
            } else {
                symbolName = symName;
            }
            JavaEntry entry = {.start=addr, .end=addr + size, .symbolName=symbolName, .fileName=fileName, .line=(unsigned int)lineNum};
            symbolList[addr] = entry;
        }
        bool readOk = !fileTmp.bad();
        fileTmp.close();
        (void)std::remove(path.c_str());
        if (!readOk) {
            symbolList.clear();
            return -1;
        }
        hasLoad = true;
    }
    return 0;
}

int JavaElf::FindElf(unsigned long addr, struct JavaEntry& javaEntry) {
    if (Load() != 0) {
        return -1;
    }
    auto it = symbolList.upper_bound(addr);
    if (it == symbolList.cbegin()) {
        return -1;
    }
    --it;
    if (addr > it->second.end) {
        return -1;
    }
    javaEntry = it->second;
    return 0;
}

struct Symbol* SymbolResolve::MapAddr(int pid, unsigned long addr)
{
    struct Symbol* data = nullptr;
    if (addr > KERNEL_START_ADDR) {
        data = this->MapKernelAddr(addr);
        if (data == nullptr) {
            auto symbol = InitializeSymbol(addr);
            symbol->module = KERNEL;
            symbol->fileName = KERNEL;
            symbolUnmap.emplace_back(symbol);
            return symbol;
        }
        data->offset = addr - data->addr;
    } else {
        data = this->MapUserAddr(pid, addr);
    }
    return data;
}

int SymbolResolve::RecordKernel()
{
    if (!this->ksymArray.empty()) {
        pcerr::New(0, "success");
        return 0;
    }
    //  Prevent multiple threads from processing kernel data at the same time.
    std::lock_guard<std::mutex> guard(kernelMutex);
    FILE* kallsyms = fopen("/proc/kallsyms", "r");
    if (__glibc_unlikely(kallsyms == nullptr)) {
        pcerr::New(LIBSYM_ERR_KALLSYMS_INVALID,
                   "libsym failed to open /proc/kallsyms, found that file /proc/kallsyms " + std::string{strerror(errno)});
        return LIBSYM_ERR_KALLSYMS_INVALID;
    }

    char line[MAX_LINE_LENGTH];
    char mode;
    __u64 addr;
    char name[KERNEL_MODULE_LNE];

    while (fgets(line, sizeof(line), kallsyms)) {
        if (sscanf(line, "%llx %c %s%*[^\n]\n", &addr, &mode, name) == EOF) {
            continue;
        }
        std::shared_ptr<Symbol> data = std::make_shared<Symbol>();
        data->symbolName = GetCharFromStr(name);
        data->mangleName = GetCharFromStr(name);
        data->addr = addr;
        data->fileName = KERNEL;
        data->module = KERNEL;
        data->lineNum = 0;
        this->ksymArray.emplace(addr, data);
    }

    fclose(kallsyms);
    pcerr::New(0, "success");
    return 0;
}

int SymbolResolve::UpdateModule(int pid, const char* moduleName, unsigned long startAddr, RecordModuleType recordModuleType)
{
    if (pid < 0) {
        pcerr::New(LIBSYM_ERR_PARAM_PID_INVALID, "libsym param process ID must be greater than 0");
        return LIBSYM_ERR_PARAM_PID_INVALID;
    }
    if (this->moduleMap.find(pid) != this->moduleMap.end()) {
        int ret = UpdateModule(pid, recordModuleType);
        if (ret != SUCCESS) {
            return ret;
        }
    }
    std::shared_ptr<ModuleMap> data = std::make_shared<ModuleMap>();
    std::string mntPoint = GetMntPoint(pid);
    data->moduleName = moduleName;
    data->start = startAddr;
    std::string recordModule = std::string{moduleName};
    if (!mntPoint.empty()) {
        data->mntPoint = mntPoint;
        recordModule = mntPoint + "/" + recordModule;
    }

    if (!SymbolUtils::IsFile(recordModule.c_str())) {
        pcerr::New(LIBSYM_ERR_FILE_NOT_RGE, "libsym detects that the input paramter fileName is not a file");
        return LIBSYM_ERR_FILE_NOT_RGE;
    }

    MyElf myElf(recordModule);
    int ret = myElf.LoadMmap();
    if (ret != SUCCESS) {
        return ret;
    }
    data->isExecFile = myElf.IsExecFile();
    if (!data->isExecFile) {
        data->bias = myElf.GetLoadBias(static_cast<off_t>(data->fileOffset));
    }
    data->moduleType = recordModuleType;
#ifndef ELF_LLVM
    this->RecordElf(recordModule.c_str());
#endif
    if (this->moduleMap.find(pid) == this->moduleMap.end()) {
        int ret = RecordModule(pid, recordModuleType);
        if (ret != 0) {
            return ret;
        }
    }
    auto &modV = moduleMap[pid];
    bool findModule = false;
    for (const auto &item : modV) {
        if (item->moduleName.compare(moduleName) == 0) {
            findModule = true;
            break;
        }
    }
    if (!findModule) {
        auto insertPos = std::lower_bound(modV.begin(), modV.end(), data->start,
            [](const std::shared_ptr<ModuleMap> &item, unsigned long start) {
                return item->start < start;
            });
        modV.insert(insertPos, data);
    }
    pcerr::New(0, "success");
    return 0;
}

struct StackAsm* SymbolResolve::MapAsmCode(const char* moduleName, unsigned long startAddr, unsigned long endAddr)
{
    struct StackAsm* stackAsm = MapAsmCodeStack(moduleName, startAddr, endAddr);
    return stackAsm;
}

struct Symbol* SymbolResolve::MapCodeAddr(const char* moduleName, unsigned long startAddr)
{
    if (!SymbolUtils::IsFile(moduleName)) {
        pcerr::New(LIBSYM_ERR_FILE_NOT_RGE, "libsym detects that the input parameter fileName is not a file");
        return nullptr;
    }
    struct Symbol* symbol = InitializeSymbol(startAddr);
    symbol->module = GetCharFromStr(moduleName);
    symbol->codeMapAddr = startAddr;

#ifndef ELF_LLVM
    if (startAddr > KERNEL_START_ADDR) {
        pcerr::New(LIBSYM_ERR_MAP_CODE_KERNEL_NOT_SUPPORT,
                   "libsym The current version does not support kernel source code matching.");
        return nullptr;
    } else {
        int ret = RecordElf(moduleName);
        if (ret != 0) {
            return nullptr;
        }
        if (this->elfMap.find(moduleName) != this->elfMap.end()) {
            this->SearchElfInfo(this->elfMap.at(moduleName), startAddr, symbol, &symbol->offset);
            if (symbol->symbolName == UNKNOWN) {
                auto ResOrErr = Symbolizer.getPLTCode(moduleName, startAddr);
                if (ResOrErr && ResOrErr->FileName == ".plt") {
                    symbol->symbolName = GetCharFromStr(ResOrErr->FunctionName);
                    symbol->mangleName = GetCharFromStr(ResOrErr->MangleName);
                    symbol->offset = ResOrErr->Offset;
                    symbol->codeMapEndAddr = ResOrErr->CodeEndAddr;
                }
            }
        }
    }

    auto ResOrErr = Symbolizer.symbolizeCode(moduleName, startAddr);

    if (ResOrErr) {
        if (ResOrErr->FileName != "<invalid>") {
            symbol->lineNum = ResOrErr->Line;
            symbol->firstLine = ResOrErr->StartLine;
            symbol->fileName = GetCharFromStr(ResOrErr->FileName);
        }

        if (symbol->symbolName == UNKNOWN && ResOrErr->FunctionName != "<invalid>") {
            symbol->symbolName = GetCharFromStr(ResOrErr->FunctionName);
            symbol->mangleName = GetCharFromStr(ResOrErr->MangleName);
            symbol->offset = ResOrErr->Offset;
            symbol->codeMapEndAddr = ResOrErr->CodeEndAddr;
        }
    }
#else 
    auto ResOrErr = Symbolizer.symbolizeCode(moduleName, startAddr);

    if (ResOrErr) {
        if (ResOrErr->FileName != "<invalid>") {
            symbol->lineNum = ResOrErr->Line;
            symbol->firstLine = ResOrErr->StartLine;
            symbol->fileName = GetCharFromStr(ResOrErr->FileName);
        }
        if (ResOrErr->FunctionName != "<invalid>") {
            symbol->symbolName = GetCharFromStr(ResOrErr->FunctionName);
            symbol->mangleName = GetCharFromStr(ResOrErr->MangleName);
            symbol->offset = ResOrErr->Offset;
            symbol->codeMapEndAddr = ResOrErr->CodeEndAddr;
        }
    }

#endif
    return symbol;
}

static const void* loadElf(off_t offset, size_t size, size_t lim, void* base) {
    if (offset + size > lim) {
        return nullptr;
    }
    return (const char*)base + offset;
}

int MyElf::LoadMmap() {
    int fd = open(filePath.c_str(), O_RDONLY);
    if (fd < 0) {
        pcerr::New(LIBSYM_ERR_OPEN_FILE_FAILED);
        return LIBSYM_ERR_OPEN_FILE_FAILED;
    }

    off_t end = lseek(fd, 0, SEEK_END);
    if (end == (off_t) - 1) {
        close(fd);
        pcerr::New(LIBSYM_ERR_READ_BUILDID);
        return LIBSYM_ERR_READ_BUILDID;
    }

    lim = end;
    base = mmap(nullptr, lim, PROT_READ, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        close(fd);
        pcerr::New(LIBSYM_ERR_READ_BUILDID);
        return LIBSYM_ERR_READ_BUILDID;
    }
    close(fd);
    return this->CheckElfHeader();
}

const void* MyElf::Load(off_t offset, size_t size) {
    return loadElf(offset, size, lim, base);
}

template<typename Ehdr, typename Phdr>
unsigned long MyElf::GetLoadBiasImpl(off_t fileOffset)
{
    Ehdr* ehdr = reinterpret_cast<Ehdr*>(base);
    Phdr* phdr = reinterpret_cast<Phdr*>(static_cast<uint8_t*>(base) + ehdr->e_phoff);
    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) {
        pageSize = 4096;
    }
    unsigned long pageMask = static_cast<unsigned long>(pageSize) - 1;
    unsigned long bias = 0;
    bool found = false;
    for (int i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD) {
            continue;
        }
        unsigned long alignedOffset = phdr[i].p_offset & ~pageMask;
        if (static_cast<unsigned long>(fileOffset) >= alignedOffset &&
            static_cast<unsigned long>(fileOffset) < phdr[i].p_offset + phdr[i].p_filesz) {
            unsigned long segBias = phdr[i].p_vaddr - phdr[i].p_offset;
            if (!found) {
                bias = segBias;
                found = true;
            }

            if (phdr[i].p_flags & PF_X) {
                return segBias;
            }
        }
    }
    return bias;
}

unsigned long MyElf::GetLoadBias(off_t fileOffset)
{
    if (elfHdr == nullptr) {
        return 0;
    }
    if (elfHdr->elfClass == ELFCLASS32) {
        return GetLoadBiasImpl<Elf32_Ehdr, Elf32_Phdr>(fileOffset);
    } else if (elfHdr->elfClass == ELFCLASS64) {
        return GetLoadBiasImpl<Elf64_Ehdr, Elf64_Phdr>(fileOffset);
    }
    return 0;
}

int MyElf::CheckElfHeader() {
    const void* elfLoad = Load(0, sizeof(ElfHdr));
    if (!elfLoad) {
        pcerr::New(LIBSYM_ERR_READ_BUILDID);
        return LIBSYM_ERR_READ_BUILDID;
    }

    elfHdr = (struct ElfHdr*) elfLoad;

    if (strncmp(elfHdr->elfFormat, "\x7f" "ELF", 4) != 0) {
        pcerr::New(LIBSYM_ERR_READ_BUILDID, "bad ELF format");
        return LIBSYM_ERR_READ_BUILDID;
    }

    if (elfHdr->elfVersion != 1) {
        pcerr::New(LIBSYM_ERR_READ_BUILDID, "bad ELF version");
        return LIBSYM_ERR_READ_BUILDID;
    }

    if (elfHdr->elfClass != ELFCLASS32 && elfHdr->elfClass != ELFCLASS64) {
        pcerr::New(LIBSYM_ERR_READ_BUILDID, "bad ELF class");
        return LIBSYM_ERR_READ_BUILDID;
    }

    if (elfHdr->elfData != 1 && elfHdr->elfData) {
        pcerr::New(LIBSYM_ERR_READ_BUILDID, "bad ELF data");
        return LIBSYM_ERR_READ_BUILDID;
    }
    return SUCCESS;
}

int MyElf::ElfGetBuildId(char** buildId)
{
    if (elfHdr->elfClass == ELFCLASS32) {
        return ElfParser<Elf32_Ehdr, Elf32_Phdr, Elf32_Shdr>(buildId);
    } else if(elfHdr->elfClass == ELFCLASS64) {
        return ElfParser<Elf64_Ehdr, Elf64_Phdr, Elf64_Shdr>(buildId);
    }
    return LIBSYM_ERR_READ_BUILDID;
}

bool MyElf::IsExecFile() 
{
    if (elfHdr->elfClass == ELFCLASS32) {
        return CheckIsExecFile<Elf32_Ehdr>();
    } else if(elfHdr->elfClass == ELFCLASS64) {
        return CheckIsExecFile<Elf64_Ehdr>();
    }
    return false;
}

template<typename Ehdr>
bool MyElf::CheckIsExecFile()
{
    Ehdr* ehdr = reinterpret_cast<Ehdr*>(base);
    return ehdr->e_type == ET_EXEC;
}

template<typename Ehdr, typename Phdr, typename Shdr>
int MyElf::ElfParser(char** buildId) 
{
    static int BUILD_ID_TYPE = 3;
    Ehdr* ehdr = reinterpret_cast<Ehdr*>(base);
    if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN) {
        pcerr::New(LIBSYM_ERR_READ_BUILDID, "bad file type");
        return LIBSYM_ERR_READ_BUILDID;
    }

    Phdr* phdr = reinterpret_cast<Phdr*>(((uint8_t*)base) + ehdr->e_phoff);
    for (int i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_NOTE) {
            continue;
        }
        const void* data = Load(phdr[i].p_offset, phdr[i].p_filesz);
        if (data == nullptr) {
            pcerr::New(LIBSYM_ERR_READ_BUILDID, "load elf data failed");
            return LIBSYM_ERR_READ_BUILDID;
        }
        auto header = (ElfNoteHeader*)data;
        auto ptr = (char*)header;
        ptr += sizeof(*header);
        char* name = ptr;
        ptr += header->nameSize;
        if (header->type == BUILD_ID_TYPE && 
            header->nameSize == sizeof("GNU") &&
            memcmp(name, "GNU", header->nameSize) == 0) {
            char buildIdStr[2*header->descSize + 1];
            memset(buildIdStr, 0, 2*header->descSize + 1);
            for (size_t j = 0; j < header->descSize; j++) {
                sprintf(buildIdStr + j*2, "%02x", ptr[j]);
            }
            buildIdStr[2 * header->descSize] = '\0';
            *buildId = InitChar(2*header->descSize);
            strcpy(*buildId, buildIdStr);
            return SUCCESS;
        }
    }
    pcerr::New(LIBSYM_ERR_READ_BUILDID, "can't find buildId");
    return LIBSYM_ERR_READ_BUILDID;
}

int SymbolResolve::GetBuildId(const char *moduleName, char **buildId)
{
    MyElf myElf(moduleName);
    int rt = myElf.LoadMmap();
    if (rt != 0) {
        return rt;
    }
    return myElf.ElfGetBuildId(buildId);
}

struct StackAsm* ReadAsmCodeFromPipe(FILE* pipe)
{
    struct StackAsm* head = nullptr;
    struct StackAsm* last = nullptr;
    int lineLen = MAX_LINE_LENGTH;
    char line[lineLen];
    std::string srcFileName = "unknown";
    unsigned int srcLineNum = 0;
    while (!feof(pipe)) {
        memset(line, 0, lineLen);
        if (!fgets(line, lineLen, pipe)) {
            break;
        }
        if (!line || (line && line[0] == '\0') || (line && line[0] == '\n')) {
            continue;
        }
        struct StackAsm* stackAsm = nullptr;
        if (strstr(line, "File Offset") != nullptr) {
            stackAsm = FirstLineMatch(line);
        }
        if (!stackAsm && head) {
            if (!CheckColonSuffix(line)) {
                continue;
            }
            if (MatchFileName(line, srcFileName, srcLineNum)) {
                continue;
            }
            AsmCode* asmCode = MatchAsmCode(line, srcFileName, srcLineNum);
            if (!asmCode) {
                continue;
            }
            struct StackAsm* current = CreateNode<struct StackAsm>();
            current->funcName = nullptr;
            current->asmCode = asmCode;
            last->next = current;
            last = current;
            continue;
        }
        if (!head && stackAsm) {
            AddTail<struct StackAsm>(&head, &stackAsm);
            last = head;
        }
        if (stackAsm && head) {
            last->next = stackAsm;
            last = stackAsm;
        }
    }
    pclose(pipe);
    pipe = nullptr;
    return head;
}

struct StackAsm* SymbolResolve::MapAsmCodeStack(
        const std::string& moduleName, unsigned long startAddr, unsigned long endAddr)
{
    char startAddrStr[ADDR_LEN];
    char endAddrStr[ADDR_LEN];

    if (!ExistPath(moduleName)) {
        pcerr::New(LIBSYM_ERR_FILE_INVALID, "file does not exist");
        return nullptr;
    }

    if (startAddr >= endAddr) {
        pcerr::New(LIBSYM_ERR_START_SMALLER_END, "libysm the end address must be greater than the start address");
        return nullptr;
    }
    if (snprintf(startAddrStr, ADDR_LEN, "0x%lx", startAddr) < 0) {
        pcerr::New(LIBSYM_ERR_SNPRINF_OPERATE_FAILED, "libsym fails to execute snprintf");
        return nullptr;
    }

    if (snprintf(endAddrStr, ADDR_LEN, "0x%lx", endAddr) < 0) {
        pcerr::New(LIBSYM_ERR_SNPRINF_OPERATE_FAILED, "libsym fails to execute snprintf");
        return nullptr;
    }

    std::string cmd = "objdump -Fld " + moduleName + " --start-address=" + std::string{startAddrStr} +
                      " --stop-address=" + std::string{endAddrStr};
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        pcerr::New(LIBSYM_ERR_CMD_OPERATE_FAILED,
                   "libsym fails to obtain the assembly instruction" + std::string{strerror(errno)});
        return nullptr;
    }
    struct StackAsm* head = ReadAsmCodeFromPipe(pipe);
    pcerr::New(0, "success");
    return head;
}

std::vector<std::shared_ptr<ModuleMap>> SymbolResolve::FindDiffMaps(
        const std::vector<std::shared_ptr<ModuleMap>>& oldMaps,
        const std::vector<std::shared_ptr<ModuleMap>>& newMaps) const
{
    std::vector<std::shared_ptr<ModuleMap>> diffMaps;
    std::set<unsigned long> oldStarts;
    for (const auto& oldMod : oldMaps) {
        oldStarts.insert(oldMod->start);
    }
    for (auto newMod : newMaps) {
        if (oldStarts.find(newMod->start) ==  oldStarts.end()) {
            diffMaps.emplace_back(newMod);
        }
    }
    return diffMaps;
}

int SymbolResolve::GetAsmCodeByAddr(const char* moduleName, unsigned long startAddr, unsigned long endAddr, char** asmCode) {
    if (!ExistPath(moduleName)) {
        pcerr::New(LIBSYM_ERR_FILE_INVALID, "libsym can't find the file: " + std::string(moduleName));
        return LIBSYM_ERR_FILE_INVALID;
    }

    if (startAddr > endAddr) {
        pcerr::New(LIBSYM_ERR_START_SMALLER_END, "libsym find that the start address is greater than the end address");
        return LIBSYM_ERR_START_SMALLER_END;
    }

    Expected<std::string> codeOrErr = Symbolizer.getAsmCode(moduleName, startAddr, endAddr);
    if (codeOrErr) {
        if (codeOrErr.get().find("LLVM_ASM_RESOLVE_FAILED") != std::string::npos) {
            pcerr::New(LIBSYM_ERR_ASM_RESOLVE_FAILED, codeOrErr.get());
            return LIBSYM_ERR_ASM_RESOLVE_FAILED;
        }
        *asmCode = InitChar(codeOrErr.get().size());
        strcpy(*asmCode, codeOrErr.get().c_str());
    } else {
        pcerr::New(LIBSYM_ERR_ASM_RESOLVE_FAILED, "libsym find can't resolve asm code");
        return LIBSYM_ERR_ASM_RESOLVE_FAILED;
    }
    return 0;
}

SymbolResolve* SymbolResolve::instance = nullptr;
std::mutex SymbolResolve::mutex;
std::mutex SymbolResolve::kernelMutex;
