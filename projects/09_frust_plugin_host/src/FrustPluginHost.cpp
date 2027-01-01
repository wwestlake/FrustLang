// Implementation - see the header for the full design writeup. Mirrors
// frust_compiler's Main.cpp JIT path (RunViaJit/ParseSource) closely,
// generalized to support multiple independently loadable/unloadable
// plugins instead of one throwaway run.

#include "frust_plugin_host/FrustPluginHost.h"
#include "frust_plugin_host/FrustPluginHostSource.h"
#include "frust_plugin_host/FrustPluginManifest.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <string>
#include <unordered_map>
#include <vector>

#include <juce_core/juce_core.h>

#include "AST.h"
#include "ASTHash.h"
#include "Codegen.h"
#include "Lexer.h"
#include "CompilerFrontend.h"
#include "Diagnostics.h"
#include "ModuleLoader.h"
#include "parser.hpp"

#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/CompileUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Triple.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

using namespace frust;

struct FrustPluginHandleImpl; // full definition below; only a pointer is needed as a map key here

namespace {

// Process-wide cache counters, read through frust_plugin_host_cache_stats (test and diagnostics hook).
struct CacheCounters {
    std::atomic<uint64_t> compiles{0};      // codegen + native emit actually performed
    std::atomic<uint64_t> diskHits{0};      // entry loaded from the persistent cache directory
    std::atomic<uint64_t> memoryHits{0};    // entry served from the in-process cache
    std::atomic<uint64_t> rejected{0};      // persistent entry found but unusable (corrupt, truncated, wrong version)
    std::atomic<uint64_t> stores{0};        // entries written to the persistent cache directory
};
CacheCounters& cacheCounters() { static CacheCounters c; return c; }

// FNV-1a 64: integrity check of the stored object (detects truncation and bit damage, not tampering).
std::uint64_t ObjectChecksum(const std::vector<char>& bytes) {
    std::uint64_t h = 1469598103934665603ull;
    for (unsigned char c : bytes) { h ^= c; h *= 1099511628211ull; }
    return h;
}

struct CachedPluginObject {
    std::string manifestJson;
    std::string nodeReflectionJson;
    std::vector<char> objectBytes;
};

// Everything here is process-wide by design (see header: the host-
// function registry and the underlying LLJIT are shared across every
// plugin load - only each plugin's own JITDylib is isolated).
struct HostState {
    std::mutex mutex;
    std::unique_ptr<llvm::orc::LLJIT> jit;
    llvm::orc::JITDylib* hostDylib = nullptr;
    uint64_t nextPluginId = 0;
    bool initAttempted = false;
    std::unordered_map<std::string, void*> registeredHostFunctions;

    // Optimization level (0 = -O0, 2 = -O2 default) and compiled-code cache.
    int32_t optLevel = 2;
    bool cacheEnabled = true;
    std::string cacheDir;
    std::string targetTriple;
    std::unordered_map<std::string, CachedPluginObject> compiledCache;

    // This host's own declared identity - see
    // frust_plugin_host_set_application_identity's header doc. Process-
    // wide like everything else here, not per-thread - a host only has
    // one identity regardless of which thread asks.
    std::string applicationId;

    // AST content hash (FRUST_LANG_SPEC.md 1.4) of the last successfully
    // loaded program for each path - lets frust_plugin_reload skip the
    // full unload/recompile/relink cycle when a reload is triggered but
    // nothing structurally changed (a no-op save, a file watcher firing
    // twice). Called with `mutex` already held, same as everything else
    // here.
    std::map<std::string, std::string> lastAstHashByPath;

    // Event subscription registry (docs/17-Plugin-Automation-Layer.md).
    // eventHandlers is the fast path fire() actually iterates.
    // handlersByPlugin exists purely so unload() can find and purge
    // exactly the handlers a given plugin owns - without it, a stale
    // handler pointing into that plugin's now-freed JIT code would be a
    // use-after-free the next time its event fired. Both guarded by
    // `mutex`, same as everything else here.
    std::unordered_map<std::string, std::vector<void(*)(void*)>> eventHandlers;
    std::unordered_map<FrustPluginHandleImpl*, std::vector<std::pair<std::string, void(*)(void*)>>> handlersByPlugin;

    // Plugin-to-plugin service registry (docs/17 section 4.3) - name ->
    // whatever opaque pointer was registered under it. servicesByPlugin
    // mirrors handlersByPlugin's role: lets unload() find and purge
    // exactly the service names a given plugin owns.
    std::unordered_map<std::string, void*> services;
    // (name, pointer) pairs, not just names - a later registration under
    // the same name from a DIFFERENT plugin can overwrite an earlier
    // one (see frust_register_service's "last call wins" convention),
    // so unload() must only erase services[name] if it still holds THIS
    // plugin's own pointer, not unconditionally by name.
    std::unordered_map<FrustPluginHandleImpl*, std::vector<std::pair<std::string, void*>>> servicesByPlugin;

    HostState() {
        if (const char* optEnv = std::getenv("FRUST_JIT_OPT")) {
            if (optEnv[0] == '0') optLevel = 0;
            else if (optEnv[0] == '1') optLevel = 1;
            else if (optEnv[0] == '2' || optEnv[0] == '3') optLevel = 2;
        }
        if (const char* cacheEnv = std::getenv("FRUST_JIT_CACHE")) {
            if (cacheEnv[0] == '0' || cacheEnv[0] == 'f' || cacheEnv[0] == 'F') cacheEnabled = false;
        }
        if (const char* dirEnv = std::getenv("FRUST_JIT_CACHE_DIR")) {
            cacheDir = dirEnv;
        }
    }

    // Script allocations go straight to the Windows heap. Resolving them from the process instead gives a Debug build's
    // scripts the CRT debugging heap, which made allocation-heavy scripts (terrain generation) about a third slower.
    // Only scripts allocate and free this memory. A host may still register its own malloc and friends over these.
    void bindScriptHeap() {
#ifdef _WIN32
        struct Heap {
            static void* allocate(std::size_t size) { return HeapAlloc(GetProcessHeap(), 0, size); }
            static void* allocateZeroed(std::size_t count, std::size_t size) {
                if (size != 0 && count > static_cast<std::size_t>(-1) / size) return nullptr;
                return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, count * size);
            }
            static void* reallocate(void* old, std::size_t size) {
                return old ? HeapReAlloc(GetProcessHeap(), 0, old, size) : HeapAlloc(GetProcessHeap(), 0, size);
            }
            static void release(void* p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
        };
        const std::pair<const char*, void*> functions[] = {
            { "malloc", reinterpret_cast<void*>(&Heap::allocate) },
            { "calloc", reinterpret_cast<void*>(&Heap::allocateZeroed) },
            { "realloc", reinterpret_cast<void*>(&Heap::reallocate) },
            { "free", reinterpret_cast<void*>(&Heap::release) } };
        llvm::orc::MangleAndInterner mangle(jit->getExecutionSession(), jit->getDataLayout());
        for (const auto& [name, address] : functions) {
            auto err = hostDylib->define(llvm::orc::absoluteSymbols({ { mangle(name),
                llvm::orc::ExecutorSymbolDef(llvm::orc::ExecutorAddr::fromPtr(address), llvm::JITSymbolFlags::Exported) } }));
            if (err) { llvm::consumeError(std::move(err)); continue; }
            registeredHostFunctions[name] = address;
        }
#endif
    }

    // Called with `mutex` already held.
    bool ensureInit() {
        if (jit) return true;
        if (initAttempted) return false; // already tried and failed once
        initAttempted = true;

        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();

        llvm::orc::LLJITBuilder builder;
        if (auto jtmbOrErr = llvm::orc::JITTargetMachineBuilder::detectHost()) {
            jtmbOrErr->getOptions().AllowFPOpFusion = llvm::FPOpFusion::Strict;
            jtmbOrErr->setCodeGenOptLevel(optLevel >= 2 ? llvm::CodeGenOptLevel::Default : llvm::CodeGenOptLevel::None);
            builder.setJITTargetMachineBuilder(std::move(*jtmbOrErr));
        } else {
            llvm::consumeError(jtmbOrErr.takeError());
        }

        auto jitOrErr = builder.create();
        if (!jitOrErr) {
            std::cerr << "frust_plugin_host: JIT init failed: " << llvm::toString(jitOrErr.takeError()) << "\n";
            return false;
        }
        jit = std::move(*jitOrErr);
        targetTriple = jit->getTargetTriple().str();

        // A dedicated JITDylib for host-registered functions (see
        // frust_plugin_register_host_function) plus process-exported
        // symbols (frust_print_str-style dllexports) - every plugin
        // JITDylib links against this one so `extern fn` resolves both
        // ways described in the header, without re-adding either
        // generator/registry per plugin load.
        auto hostJDOrErr = jit->createJITDylib("frust_plugin_host.hostfns");
        if (!hostJDOrErr) {
            std::cerr << "frust_plugin_host: failed to create host function dylib\n";
            jit.reset();
            return false;
        }
        hostDylib = &*hostJDOrErr;

        auto generator = llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
            jit->getDataLayout().getGlobalPrefix());
        if (generator) {
            hostDylib->addGenerator(std::move(*generator));
        }
        bindScriptHeap();

        return true;
    }
};

HostState& state() {
    static HostState s;
    return s;
}

// Set only around frust_plugin_call_on_init()'s call into a plugin's
// own `on_init` - the window during which frust_register_event_handler
// can attribute a registration to a specific plugin for automatic
// cleanup on unload. thread_local so concurrent init calls on different
// threads (unlikely today, but not precluded) don't cross-contaminate
// ownership.
thread_local FrustPluginHandleImpl* g_registeringHandle = nullptr;

// See frust_plugin_last_error()'s declaration - mirrors every existing
// std::cerr write (unchanged, still happens) into a thread-local string
// a GUI host with no visible console can actually show the user.
thread_local std::string g_lastError;

void reportError(const std::string& msg) {
    std::cerr << "frust_plugin_host: " << msg << "\n";
    g_lastError = msg;
}

// Parses a single .frust file - same shape as Main.cpp's ParseSource,
// duplicated here rather than shared because it isn't part of
// frust_lang's public header surface (it's a free function local to
// frust_compiler's own Main.cpp).
Program* ParsePluginSource(std::istream& input, AstArena& arena, std::vector<std::string>& parseErrors) {
    Lexer lexer(&input);
    Program* result = nullptr;
    std::vector<ParseError> structuredErrors; // unused here, same as Main.cpp's own ParseSource
    Parser parser(lexer, arena, parseErrors, result, structuredErrors);
    parser.parse();
    parseErrors.insert(parseErrors.end(), lexer.errors.begin(), lexer.errors.end());
    if (result) ResolveImports(result, arena, parseErrors);
    return result;
}

// Parent directory of `path` (everything before the last '/' or '\',
// or "." if there's no separator at all) - plain string manipulation
// rather than pulling in juce::File here just for this; ModuleLoader's
// own ResolveSelfUses (which this calls into) already depends on JUCE
// internally, that dependency doesn't need to spread to this file too.
std::string ParentDirOf(const std::string& path) {
    size_t pos = path.find_last_of("/\\");
    return (pos == std::string::npos) ? "." : path.substr(0, pos);
}

// Shared Phase 1 of frust_plugin_load()/frust_plugin_peek_manifest():
// parse `path` and codegen it into a fresh, not-yet-linked
// llvm::Module - reports the error (reportError) and returns false on
// any failure, in which case the caller has nothing further to do.
// Takes s.mutex internally (ensureInit/computeAstHash's own needs) but
// releases it before returning either way - callers do their own
// manifest-reading work outside any lock, same reasoning as before
// (IsCompatible()'s dependents take that same lock themselves).
bool DebugTicksRequested();
std::string MakeCacheKey(const std::string& astHash, int32_t optLevel, bool dbgTicks, const std::string& triple);
bool TryLoadCacheEntry(const std::string& cacheKey, CachedPluginObject& out);
void DiscardCacheEntry(const std::string& cacheKey);

bool CompilePluginModule(const std::string& path,
                          std::unique_ptr<llvm::LLVMContext>& outContext,
                          std::unique_ptr<llvm::Module>& outModule,
                          std::string& outAstHash,
                          CachedPluginObject* outCached = nullptr) {
    auto& s = state();
    int32_t optLevel = 2;
    std::string triple;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.ensureInit()) return false;
        optLevel = s.optLevel;
        triple = s.targetTriple;
    }

    // The path-based load reads through the host's file reader (frust::SetFileReader). The plugin
    // host itself opens no file: a host that never installs a reader can only load from source text.
    std::string sourceText;
    if (!frust::ReadFileThroughHost(path, sourceText)) {
        reportError("cannot read '" + path + "' (no file access installed, or no such file)");
        return false;
    }
    std::istringstream file(sourceText);

    AstArena arena;
    std::vector<std::string> parseErrors;
    Program* prog = ParsePluginSource(file, arena, parseErrors);
    if (!parseErrors.empty() || !prog) {
        std::string msg = std::to_string(parseErrors.size()) + " error(s) loading '" + path + "'";
        for (const auto& err : parseErrors) msg += "\n  " + err;
        reportError(msg);
        return false;
    }

    // Multi-file plugin support (LANGUAGE_GAPS.md #8) - `path`'s own
    // `use self::X;` lines resolve against sibling files in the same
    // directory (`X.frust` tried first, then `X.fr`), merged directly
    // into `prog`. A no-op for a plugin with no self-use decls at all -
    // every existing single-file plugin is unaffected.
    const std::string baseDir = ParentDirOf(path);
    const frust::SourceProvider siblings = [&baseDir](const std::string& name, std::string& text) {
        return frust::ReadFileThroughHost(baseDir + "/" + name, text);
    };
    if (!ResolveSelfUsesWith(prog, arena, siblings, parseErrors)) {
        std::string msg = std::to_string(parseErrors.size()) + " error(s) resolving 'use self::' for '" + path + "'";
        for (const auto& err : parseErrors) msg += "\n  " + err;
        reportError(msg);
        return false;
    }

    outAstHash = computeAstHash(*prog);
    const bool dbgTicks = DebugTicksRequested();
    if (outCached != nullptr) {
        const std::string cacheKey = MakeCacheKey(outAstHash, optLevel, dbgTicks, triple);
        if (TryLoadCacheEntry(cacheKey, *outCached)) {
            return true;
        }
    }

    outContext = std::make_unique<llvm::LLVMContext>();
    outModule = std::make_unique<llvm::Module>(path, *outContext);

    Codegen codegen(*outContext, *outModule);
    codegen.setEmitDebugTicks(dbgTicks);
    if (!codegen.compileProgram(*prog)) {
        reportError("codegen failed for '" + path + "'");
        return false;
    }
    return true;
}

// Shared Phase 2 (part A): finds the embedded manifest global on an
// already-compiled module (Codegen::compileManifestDecl's
// kFrustPluginManifestGlobalName), or nullptr if the source had no
// `manifest "...";` declaration at all. AllowInternal=true is
// required: the global is PrivateLinkage (deliberately, so it's never
// a resolvable extern JIT symbol - see compileManifestDecl's comment),
// and Module::getGlobalVariable() silently returns null for local-
// linkage globals unless explicitly told to allow them.
llvm::GlobalVariable* FindManifestGlobal(llvm::Module& module) {
    auto* gv = module.getGlobalVariable(kFrustPluginManifestGlobalName, /*AllowInternal=*/true);
    return (gv && gv->hasInitializer()) ? gv : nullptr;
}

// Shared Phase 2 (part B): pulls the raw JSON text out of a manifest
// global already confirmed to exist by FindManifestGlobal. nullopt
// only for a genuinely malformed constant (wrong LLVM constant kind) -
// should not happen for anything Codegen itself ever emitted, but
// checked rather than assumed.
std::optional<std::string> ExtractManifestString(llvm::GlobalVariable& manifestGV) {
    auto* manifestData = llvm::dyn_cast<llvm::ConstantDataArray>(manifestGV.getInitializer());
    if (!manifestData || !manifestData->isCString()) return std::nullopt;
    return manifestData->getAsCString().str();
}

llvm::GlobalVariable* FindNodeReflectionGlobal(llvm::Module& module) {
    auto* gv = module.getGlobalVariable(kFrustNodeReflectionGlobalName, /*AllowInternal=*/true);
    return (gv && gv->hasInitializer()) ? gv : nullptr;
}

bool MergeNodeReflectionJson(frust_plugin_host::PluginManifest& manifest,
                             const std::string& reflection,
                             const std::string& context) {
    if (!manifest.nodeLibraries.empty()) {
        reportError("manifest '" + context + "' declares nodeLibraries directly; declare FRust 'node' functions instead");
        return false;
    }
    if (reflection.empty()) return true;
    juce::var value;
    const auto result = juce::JSON::parse(reflection, value);
    if (result.failed() || !value.isObject()) {
        reportError("invalid compiler-generated node reflection in '" + context + "'");
        return false;
    }
    auto* object = value.getDynamicObject();
    const auto nodes = object->getProperty("nodes");
    if (!nodes.isArray()) {
        reportError("compiler-generated node reflection has no nodes array in '" + context + "'");
        return false;
    }
    juce::DynamicObject::Ptr descriptor(new juce::DynamicObject());
    descriptor->setProperty("id", juce::String(manifest.name + ".nodes"));
    descriptor->setProperty("displayName", juce::String(manifest.name));
    descriptor->setProperty("description", "Compiler-reflected FRust node library.");
    descriptor->setProperty("target", "behavior");
    juce::Array<juce::var> sourceModules;
    for (const auto& mod : manifest.nodeSourceModules) sourceModules.add(juce::String(mod));
    descriptor->setProperty("sourceModules", sourceModules);
    descriptor->setProperty("nodes", nodes);
    manifest.nodeLibraries.push_back({ manifest.name + ".nodes", juce::JSON::toString(juce::var(descriptor.get()), true).toStdString() });
    return true;
}

bool MergeNodeReflection(frust_plugin_host::PluginManifest& manifest, llvm::Module& module, const std::string& context) {
    if (!manifest.nodeLibraries.empty()) {
        reportError("manifest '" + context + "' declares nodeLibraries directly; declare FRust 'node' functions instead");
        return false;
    }
    auto* reflectionGV = FindNodeReflectionGlobal(module);
    if (reflectionGV == nullptr) return true;
    const auto reflection = ExtractManifestString(*reflectionGV);
    if (!reflection) {
        reportError("malformed node reflection constant in '" + context + "'");
        return false;
    }
    return MergeNodeReflectionJson(manifest, *reflection, context);
}

void OptimisePluginModule(llvm::Module& module, int32_t optLevel) {
    if (optLevel <= 0) return;
    llvm::LoopAnalysisManager LAM;
    llvm::FunctionAnalysisManager FAM;
    llvm::CGSCCAnalysisManager CGAM;
    llvm::ModuleAnalysisManager MAM;

    llvm::PassBuilder PB;
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

    const auto level = (optLevel == 1) ? llvm::OptimizationLevel::O1 : llvm::OptimizationLevel::O2;
    llvm::ModulePassManager MPM = PB.buildPerModuleDefaultPipeline(level);
    MPM.run(module, MAM);
}

bool EmitNativeObject(llvm::orc::LLJIT& jit, llvm::Module& module, std::vector<char>& outBytes) {
    module.setDataLayout(jit.getDataLayout());
    module.setTargetTriple(jit.getTargetTriple().str());
    auto objOrErr = jit.getIRCompileLayer().getCompiler()(module);
    if (!objOrErr) {
        llvm::consumeError(objOrErr.takeError());
        return false;
    }
    const auto buf = (*objOrErr)->getBuffer();
    if (buf.empty()) return false;
    outBytes.assign(buf.begin(), buf.end());
    return true;
}

bool DebugTicksRequested() {
    if (const char* env = std::getenv("FRUST_DEBUG_TICKS")) {
        return env[0] == '1' || env[0] == 't' || env[0] == 'T';
    }
    return false;
}

// ---- Persistent cache maintenance ---------------------------------------------------------------------------------
// Entries are keyed by AST content hash, so editing a script leaves its old entry orphaned. An entry is "live" when this
// process loaded or stored it; its file time is refreshed on use so a later process also sees it as recently used. An orphan
// is an entry nobody has used for `maxAgeSeconds`, a legacy-format or half-written entry, or (when the directory is over
// `maxBytes`) the least recently used entries. Live entries and anything younger than `graceSeconds` (a concurrent process's
// fresh store, an in-flight write) are never removed. Maintenance runs once per process on a background thread.
struct CacheRetention {
    std::uint64_t maxBytes = 1024ull * 1024ull * 1024ull;
    std::uint64_t maxAgeSeconds = 30ull * 24ull * 3600ull;
    std::uint64_t graceSeconds = 600;
};
struct MaintenanceCounters {
    std::atomic<uint64_t> runs{0}, removedEntries{0}, removedBytes{0}, keptEntries{0}, keptBytes{0};
};
MaintenanceCounters& maintenanceCounters() { static MaintenanceCounters c; return c; }

std::mutex& liveKeysMutex() { static std::mutex m; return m; }
std::set<std::string>& liveKeys() { static std::set<std::string> k; return k; }
void MarkCacheKeyLive(const std::string& key) {
    std::lock_guard<std::mutex> lock(liveKeysMutex());
    liveKeys().insert(key);
}

CacheRetention RetentionFromEnvironment() {
    CacheRetention r;
    if (const char* v = std::getenv("FRUST_JIT_CACHE_MAX_MB")) { const long long mb = std::atoll(v); if (mb > 0) r.maxBytes = static_cast<std::uint64_t>(mb) * 1024ull * 1024ull; }
    if (const char* v = std::getenv("FRUST_JIT_CACHE_MAX_AGE_DAYS")) { const long long d = std::atoll(v); if (d > 0) r.maxAgeSeconds = static_cast<std::uint64_t>(d) * 24ull * 3600ull; }
    return r;
}

// Refreshes an entry's use time (at most hourly per entry, so a warm start does not write every file).
void TouchCacheEntry(const std::filesystem::path& metaPath) {
    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    const auto last = std::filesystem::last_write_time(metaPath, ec);
    if (!ec && now - last > std::chrono::hours(1)) std::filesystem::last_write_time(metaPath, now, ec);
}

struct CacheMaintenanceResult { std::uint64_t removedEntries = 0, removedBytes = 0, keptEntries = 0, keptBytes = 0; };

CacheMaintenanceResult ReclaimCacheDirectory(const std::string& dir, const CacheRetention& policy) {
    namespace fs = std::filesystem;
    CacheMaintenanceResult result;
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return result;
    const auto now = fs::file_time_type::clock::now();
    auto ageSeconds = [&](const fs::file_time_type& t) {
        return t > now ? std::uint64_t(0) : static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(now - t).count());
    };
    struct Entry { std::string key; fs::path meta, obj; std::uint64_t bytes = 0, age = ~0ull; bool hasMeta = false, hasObj = false; };
    std::map<std::string, Entry> entries;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        const std::string name = it->path().filename().string();
        const auto size = static_cast<std::uint64_t>(it->file_size(fec));
        const auto age = ageSeconds(it->last_write_time(fec));
        auto endsWith = [&](const char* suf) { const std::string x(suf); return name.size() > x.size() && name.compare(name.size() - x.size(), x.size(), x) == 0; };
        if (endsWith(".tmp")) {   // abandoned partial write
            if (age > policy.graceSeconds) { fs::remove(it->path(), fec); result.removedBytes += size; }
            continue;
        }
        std::string key;
        bool isMeta = false;
        if (endsWith(".fmeta.json")) { key = name.substr(0, name.size() - 11); isMeta = true; }
        else if (endsWith(".fobj")) key = name.substr(0, name.size() - 5);
        else continue;   // not ours
        auto& e = entries[key];
        e.key = key; e.bytes += size; e.age = std::min(e.age, age);
        if (isMeta) { e.meta = it->path(); e.hasMeta = true; } else { e.obj = it->path(); e.hasObj = true; }
    }
    std::set<std::string> live;
    { std::lock_guard<std::mutex> lock(liveKeysMutex()); live = liveKeys(); }

    auto remove = [&](Entry& e) {
        std::error_code rec;
        if (e.hasMeta) fs::remove(e.meta, rec);
        if (e.hasObj) fs::remove(e.obj, rec);
        result.removedEntries++; result.removedBytes += e.bytes;
    };
    std::vector<Entry*> survivors;
    std::uint64_t total = 0;
    for (auto& [key, e] : entries) {
        const bool isLive = live.count(key) != 0;
        const bool protectedNow = isLive || e.age <= policy.graceSeconds;
        const bool halfWritten = !(e.hasMeta && e.hasObj);
        const bool legacy = key.rfind("v2_", 0) != 0;
        if (!protectedNow && (halfWritten || legacy || e.age > policy.maxAgeSeconds)) { remove(e); continue; }
        survivors.push_back(&e); total += e.bytes;
    }
    if (total > policy.maxBytes) {   // least recently used first, never live or fresh
        std::sort(survivors.begin(), survivors.end(), [](const Entry* a, const Entry* b) { return a->age > b->age; });
        for (Entry* e : survivors) {
            if (total <= policy.maxBytes) break;
            if (live.count(e->key) != 0 || e->age <= policy.graceSeconds) continue;
            remove(*e); total -= e->bytes; e->bytes = 0; e->key.clear();
        }
    }
    for (Entry* e : survivors) if (!e->key.empty()) { result.keptEntries++; result.keptBytes += e->bytes; }
    auto& mc = maintenanceCounters();
    mc.runs++; mc.removedEntries += result.removedEntries; mc.removedBytes += result.removedBytes;
    mc.keptEntries = result.keptEntries; mc.keptBytes = result.keptBytes;
    return result;
}

// Starts the once-per-process background pass the first time the persistent directory is used. Never blocks the caller.
struct MaintenanceThread {
    std::thread t;
    std::mutex m;
    std::condition_variable cv;
    bool stop = false;
    ~MaintenanceThread() {
        { std::lock_guard<std::mutex> lock(m); stop = true; }
        cv.notify_all();
        if (t.joinable()) t.join();
    }
};
// The pass waits (default 30 s) so the session's own loads are marked live first; process exit wakes it immediately.
void MaybeStartCacheMaintenance(const std::string& dir) {
    static std::once_flag once;
    static MaintenanceThread holder;
    std::call_once(once, [&] {
        if (const char* off = std::getenv("FRUST_JIT_CACHE_MAINTENANCE")) { if (off[0] == '0') return; }
        long long delayMs = 30000;
        if (const char* d = std::getenv("FRUST_JIT_CACHE_MAINTENANCE_DELAY_MS")) delayMs = std::atoll(d);
        const auto policy = RetentionFromEnvironment();
        holder.t = std::thread([dir, policy, delayMs] {
            {
                std::unique_lock<std::mutex> lock(holder.m);
                if (holder.cv.wait_for(lock, std::chrono::milliseconds(delayMs), [] { return holder.stop; })) return;
            }
            ReclaimCacheDirectory(dir, policy);
        });
    });
}

std::string MakeCacheKey(const std::string& astHash, int32_t optLevel, bool dbgTicks, const std::string& triple) {
    std::string cleanTriple;
    cleanTriple.reserve(triple.size());
    for (unsigned char c : triple) {
        cleanTriple.push_back(std::isalnum(c) ? static_cast<char>(c) : '_');
    }
    return "v2_" + astHash + "_o" + std::to_string(optLevel) + "_d" + (dbgTicks ? "1" : "0") + "_" + cleanTriple
        + "_c" FRUST_COMPILER_STAMP;
}

bool TryLoadCacheEntry(const std::string& cacheKey, CachedPluginObject& out) {
    auto& s = state();
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.cacheEnabled) return false;
        if (auto it = s.compiledCache.find(cacheKey); it != s.compiledCache.end()) {
            out = it->second;
            cacheCounters().memoryHits++;
            MarkCacheKeyLive(cacheKey);
            return true;
        }
        dir = s.cacheDir;
    }
    if (dir.empty()) return false;
    MaybeStartCacheMaintenance(dir);

    std::error_code ec;
    const auto metaPath = std::filesystem::path(dir) / (cacheKey + ".fmeta.json");
    const auto objPath = std::filesystem::path(dir) / (cacheKey + ".fobj");
    if (!std::filesystem::is_regular_file(metaPath, ec) || !std::filesystem::is_regular_file(objPath, ec))
        return false;

    // From here on a present-but-unusable entry is deleted and reported as a miss, so the caller recompiles and
    // rewrites it. A damaged cache file must never fail a plugin load.
    auto reject = [&]() {
        cacheCounters().rejected++;
        std::error_code rmEc;
        std::filesystem::remove(metaPath, rmEc);
        std::filesystem::remove(objPath, rmEc);
        return false;
    };

    std::ifstream metaIn(metaPath, std::ios::binary);
    std::ifstream objIn(objPath, std::ios::binary);
    if (!metaIn || !objIn) return reject();

    std::ostringstream metaBuf;
    metaBuf << metaIn.rdbuf();
    juce::var metaVar;
    if (juce::JSON::parse(metaBuf.str(), metaVar).failed() || !metaVar.isObject()) return reject();
    auto* obj = metaVar.getDynamicObject();
    if (!obj || static_cast<int>(obj->getProperty("version")) != 2) return reject();

    std::vector<char> bytes((std::istreambuf_iterator<char>(objIn)), std::istreambuf_iterator<char>());
    if (bytes.empty()) return reject();
    if (static_cast<std::int64_t>(obj->getProperty("objectSize")) != static_cast<std::int64_t>(bytes.size())) return reject();
    if (obj->getProperty("objectChecksum").toString().toStdString() != std::to_string(ObjectChecksum(bytes))) return reject();

    out.manifestJson = obj->getProperty("manifest").toString().toStdString();
    out.nodeReflectionJson = obj->getProperty("nodeReflection").toString().toStdString();
    out.objectBytes = std::move(bytes);
    if (out.manifestJson.empty()) { out = {}; return reject(); }

    cacheCounters().diskHits++;
    MarkCacheKeyLive(cacheKey);
    TouchCacheEntry(metaPath);
    MaybeStartCacheMaintenance(dir);
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.cacheEnabled) s.compiledCache[cacheKey] = out;
    return true;
}

// Removes one entry from the in-process cache and the persistent directory.
void DiscardCacheEntry(const std::string& cacheKey) {
    auto& s = state();
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.compiledCache.erase(cacheKey);
        dir = s.cacheDir;
    }
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(dir) / (cacheKey + ".fmeta.json"), ec);
    std::filesystem::remove(std::filesystem::path(dir) / (cacheKey + ".fobj"), ec);
}

void SaveCacheEntry(const std::string& cacheKey, const CachedPluginObject& entry) {
    auto& s = state();
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.cacheEnabled) return;
        s.compiledCache[cacheKey] = entry;
        dir = s.cacheDir;
    }
    if (dir.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return;

    const auto metaPath = std::filesystem::path(dir) / (cacheKey + ".fmeta.json");
    const auto objPath = std::filesystem::path(dir) / (cacheKey + ".fobj");
    const auto metaTmp = std::filesystem::path(dir) / (cacheKey + ".fmeta.json.tmp");
    const auto objTmp = std::filesystem::path(dir) / (cacheKey + ".fobj.tmp");

    {
        std::ofstream objOut(objTmp, std::ios::binary | std::ios::trunc);
        if (!objOut) return;
        objOut.write(entry.objectBytes.data(), static_cast<std::streamsize>(entry.objectBytes.size()));
        if (!objOut) return;
    }
    {
        juce::DynamicObject::Ptr meta(new juce::DynamicObject());
        meta->setProperty("version", 2);
        meta->setProperty("objectSize", static_cast<juce::int64>(entry.objectBytes.size()));
        meta->setProperty("objectChecksum", juce::String(std::to_string(ObjectChecksum(entry.objectBytes))));
        meta->setProperty("manifest", juce::String(entry.manifestJson));
        meta->setProperty("nodeReflection", juce::String(entry.nodeReflectionJson));
        std::ofstream metaOut(metaTmp, std::ios::binary | std::ios::trunc);
        if (!metaOut) return;
        const auto text = juce::JSON::toString(juce::var(meta.get()), true).toStdString();
        metaOut.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!metaOut) return;
    }
    std::filesystem::rename(objTmp, objPath, ec);
    if (ec) {
        std::filesystem::remove(objTmp, ec);
        std::filesystem::remove(metaTmp, ec);
        return;
    }
    std::filesystem::rename(metaTmp, metaPath, ec);
    if (ec) {
        std::filesystem::remove(metaTmp, ec);
        return;
    }
    cacheCounters().stores++;
    MarkCacheKeyLive(cacheKey);
}

// Same as CompilePluginModule, but the source is TEXT the host handed over
// (request.sources[0] is the plugin) and everything else the compile asks for
// - sibling files for `use self::x;`, pods for `use pod;` / `import` - comes
// from the request's providers. No file is opened. `request.sources[0].name`
// is only a label for diagnostics and the reload cache.
bool CompilePluginSource(const frust::CompileRequest& request,
                         std::unique_ptr<llvm::LLVMContext>& outContext,
                         std::unique_ptr<llvm::Module>& outModule,
                         std::string& outAstHash,
                         CachedPluginObject* outCached = nullptr) {
    auto& s = state();
    int32_t optLevel = 2;
    std::string triple;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.ensureInit()) return false;
        optLevel = s.optLevel;
        triple = s.targetTriple;
    }

    const std::string& name = request.sources.front().name;

    AstArena arena;
    frust::CompileResult front;
    Program* prog = frust::BuildProgram(request, arena, front);
    if (prog == nullptr) {
        std::string msg = std::to_string(front.diagnostics.size()) + " error(s) loading '" + name + "'";
        for (const auto& d : front.diagnostics) msg += "\n  " + frust::FormatDiagnostic(d);
        reportError(msg);
        return false;
    }

    outAstHash = computeAstHash(*prog);
    const bool dbgTicks = DebugTicksRequested();
    if (outCached != nullptr) {
        const std::string cacheKey = MakeCacheKey(outAstHash, optLevel, dbgTicks, triple);
        if (TryLoadCacheEntry(cacheKey, *outCached)) {
            return true;
        }
    }

    outContext = std::make_unique<llvm::LLVMContext>();
    outModule = std::make_unique<llvm::Module>(name, *outContext);

    std::ostringstream codegenText;
    bool codegenOk = false;
    {
        frust::DiagnosticCapture capture(codegenText);
        Codegen codegen(*outContext, *outModule);
        codegen.setEmitDebugTicks(dbgTicks);
        codegenOk = codegen.compileProgram(*prog);
    }
    if (!codegenOk) {
        std::string msg = "codegen failed for '" + name + "'";
        if (!codegenText.str().empty()) msg += "\n  " + codegenText.str();
        reportError(msg);
        return false;
    }
    return true;
}

// A request for a plugin loaded from a name, text, and the C ABI's sibling-file callback.
frust::CompileRequest MakeSourceRequest(const std::string& name, const std::string& text,
                                        FrustPluginSourceProvider provider, void* providerUserData) {
    frust::CompileRequest request;
    request.sources.push_back({ name, text });
    if (provider) {
        request.siblingFiles = [provider, providerUserData](const std::string& fileName, std::string& out) {
            const char* content = provider(fileName.c_str(), providerUserData);
            if (!content) return false;
            out = content;
            return true;
        };
    }
    return request;
}

} // namespace

struct FrustPluginHandleImpl {
    std::string path;
    std::string dylibName;
    llvm::orc::JITDylib* dylib = nullptr;
    // Always populated for a handle actually returned by
    // frust_plugin_load() - "no manifest, no load" means a plugin that
    // got this far necessarily had one, already parsed and verified
    // compatible. See frust_plugin_get_manifest.
    frust_plugin_host::PluginManifest manifest;
    std::unordered_map<std::string, void*> fnCache;
};

// Phases 2 and 3 of a load: read and check the embedded manifest, optimize &
// emit/cache native object code, then link into the JIT. Shared by loading
// from a path and from source text; `path` is the path or the name given for
// the source. When `cached` is already populated (cache hit), `module` is null
// and codegen + LLVM optimization + backend codegen are skipped completely.
static FrustPluginHandle LinkPlugin(const std::string& pathString,
                                    std::unique_ptr<llvm::LLVMContext> context,
                                    std::unique_ptr<llvm::Module> module,
                                    const std::string& astHash,
                                    CachedPluginObject cached = {}) {
    // Ensure Module is always destroyed before LLVMContext on every return path
    // (MSVC tears down value parameters left-to-right).
    struct ModuleFirstGuard {
        std::unique_ptr<llvm::Module>& mod;
        ~ModuleFirstGuard() { mod.reset(); }
    } moduleGuard{module};

    auto& s = state();
    const char* path = pathString.c_str();
    const bool fromCache = !cached.objectBytes.empty();

    // Phase 2: NO MANIFEST, NO LOAD. Extract manifest and node reflection
    // BEFORE running LLVM optimization passes (GlobalDCE removes unreferenced
    // PrivateLinkage string globals). Deliberately OUTSIDE s.mutex because
    // IsCompatible() acquires s.mutex internally.
    std::string manifestJson;
    std::string nodeReflectionJson;
    if (fromCache) {
        manifestJson = cached.manifestJson;
        nodeReflectionJson = cached.nodeReflectionJson;
    } else {
        auto* manifestGV = FindManifestGlobal(*module);
        if (!manifestGV) {
            reportError("refusing to load '" + std::string(path) + "': no embedded plugin manifest "
                "(every plugin must declare its own 'manifest \"{ ... }\";' - see docs/17-Plugin-Automation-Layer.md)");
            return nullptr;
        }
        auto extracted = ExtractManifestString(*manifestGV);
        if (!extracted) {
            reportError("refusing to load '" + std::string(path) + "': malformed embedded manifest constant");
            return nullptr;
        }
        manifestJson = std::move(*extracted);
        if (auto* reflectionGV = FindNodeReflectionGlobal(*module)) {
            auto refl = ExtractManifestString(*reflectionGV);
            if (!refl) {
                reportError("malformed node reflection constant in '" + std::string(path) + "'");
                return nullptr;
            }
            nodeReflectionJson = std::move(*refl);
        }
    }

    auto parsedManifest = frust_plugin_host::ParseManifestJson(manifestJson, path);
    if (!parsedManifest) {
        reportError("refusing to load '" + std::string(path) + "': embedded manifest failed to parse "
            "(see stderr above for the JSON error)");
        return nullptr;
    }
    if (!MergeNodeReflectionJson(*parsedManifest, nodeReflectionJson, path)) return nullptr;
    if (!frust_plugin_host::IsCompatible(*parsedManifest)) {
        reportError("refusing to load '" + std::string(path) + "': " +
            frust_plugin_host::LastIncompatibilityReason());
        return nullptr;
    }

    int32_t optLevel = 2;
    bool cacheEnabled = true;
    std::string triple;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        optLevel = s.optLevel;
        cacheEnabled = s.cacheEnabled;
        triple = s.targetTriple;
    }

    // Optimize IR OUTSIDE s.mutex, then emit native object via LLJIT's own IRCompiler
    // (guaranteed exact DataLayout, TargetTriple, RelocModel, and CodeModel match).
    std::vector<char> objectBytes;
    if (fromCache) {
        objectBytes = std::move(cached.objectBytes);
    } else {
        cacheCounters().compiles++;
        OptimisePluginModule(*module, optLevel);
        if (cacheEnabled) {
            bool emitted = false;
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                if (s.jit) emitted = EmitNativeObject(*s.jit, *module, objectBytes);
            }
            if (emitted) {
                CachedPluginObject entry;
                entry.manifestJson = manifestJson;
                entry.nodeReflectionJson = nodeReflectionJson;
                entry.objectBytes = objectBytes;
                const std::string cacheKey = MakeCacheKey(astHash, optLevel, DebugTicksRequested(), triple);
                SaveCacheEntry(cacheKey, entry);
            }
        }
    }

    // Phase 3: compatible - actually link it into the JIT. s.ensureInit()
    // already succeeded in Phase 1 and s.jit persists across the gap.
    std::lock_guard<std::mutex> lock(s.mutex);

    std::string dylibName = "frust_plugin#" + std::to_string(s.nextPluginId++) + ":" + path;
    auto jdOrErr = s.jit->createJITDylib(dylibName);
    if (!jdOrErr) {
        reportError("failed to create JITDylib for '" + std::string(path) + "'");
        return nullptr;
    }
    llvm::orc::JITDylib& JD = *jdOrErr;
    // Look up the plugin's own symbols, then the host dylib. The host dylib holds the functions the application registered
    // and the process symbols, and it must win over anything else on the default link order so an embedding application can
    // supply its own implementation of a runtime symbol (for example exit, see creation/frust/PanicGuard.h).
    JD.setLinkOrder({{&JD, llvm::orc::JITDylibLookupFlags::MatchAllSymbols},
                     {s.hostDylib, llvm::orc::JITDylibLookupFlags::MatchAllSymbols}});

    bool linkedObject = false;
    if (!objectBytes.empty()) {
        auto memBuf = llvm::MemoryBuffer::getMemBufferCopy(
            llvm::StringRef(objectBytes.data(), objectBytes.size()), pathString);
        if (auto err = s.jit->addObjectFile(JD, std::move(memBuf))) {
            if (fromCache) {
                reportError("cached JIT object load failed for '" + std::string(path) + "': " + llvm::toString(std::move(err)));
                if (auto rmErr = s.jit->getExecutionSession().removeJITDylib(JD)) llvm::consumeError(std::move(rmErr));
                return nullptr;
            }
            llvm::consumeError(std::move(err));
        } else {
            linkedObject = true;
            // Always destroy Module before LLVMContext (MSVC tears down value
            // parameters left-to-right, which would free context before module).
            module.reset();
            context.reset();
        }
    }

    if (!linkedObject) {
        if (!module || !context) {
            reportError("JIT module missing for '" + std::string(path) + "'");
            if (auto rmErr = s.jit->getExecutionSession().removeJITDylib(JD)) llvm::consumeError(std::move(rmErr));
            return nullptr;
        }
        // The module compiles to machine code the first time any of its symbols is looked up, and that can take seconds. Do it
        // here, while the plugin loads, so it never happens inside a host's first call (a game tick or a network pump).
        std::string warmSymbol;
        for (const auto& function : *module)
            if (!function.isDeclaration()) { warmSymbol = function.getName().str(); break; }

        llvm::orc::ThreadSafeContext tsc(std::move(context));
        llvm::orc::ThreadSafeModule tsm(std::move(module), tsc);
        if (auto err = s.jit->addIRModule(JD, std::move(tsm))) {
            reportError("JIT module load failed for '" + std::string(path) + "': " + llvm::toString(std::move(err)));
            if (auto rmErr = s.jit->getExecutionSession().removeJITDylib(JD)) {
                llvm::consumeError(std::move(rmErr));
            }
            return nullptr;
        }

        if (!warmSymbol.empty()) {
            auto warmed = s.jit->lookup(JD, warmSymbol);
            if (!warmed) {
                reportError("JIT compile failed for '" + std::string(path) + "': " + llvm::toString(warmed.takeError()));
                if (auto rmErr = s.jit->getExecutionSession().removeJITDylib(JD)) llvm::consumeError(std::move(rmErr));
                return nullptr;
            }
        }
    }

    s.lastAstHashByPath[path] = astHash;

    auto* handle = new FrustPluginHandleImpl();
    handle->path = path;
    handle->dylibName = dylibName;
    handle->dylib = &JD;
    handle->manifest = std::move(*parsedManifest);
    return handle;
}

extern "C" {

FRUST_PLUGIN_HOST_API void frust_plugin_host_cache_stats(uint64_t* compiles, uint64_t* diskHits, uint64_t* memoryHits,
                                                         uint64_t* rejected, uint64_t* stores) {
    auto& c = cacheCounters();
    if (compiles) *compiles = c.compiles.load();
    if (diskHits) *diskHits = c.diskHits.load();
    if (memoryHits) *memoryHits = c.memoryHits.load();
    if (rejected) *rejected = c.rejected.load();
    if (stores) *stores = c.stores.load();
}

FRUST_PLUGIN_HOST_API void frust_plugin_host_cache_reclaim(uint64_t maxBytes, uint64_t maxAgeSeconds, uint64_t graceSeconds,
                                                           uint64_t* removedEntries, uint64_t* removedBytes,
                                                           uint64_t* keptEntries, uint64_t* keptBytes) {
    std::string dir;
    { auto& s = state(); std::lock_guard<std::mutex> lock(s.mutex); dir = s.cacheDir; }
    CacheRetention policy = RetentionFromEnvironment();
    if (maxBytes) policy.maxBytes = maxBytes;
    if (maxAgeSeconds) policy.maxAgeSeconds = maxAgeSeconds;
    policy.graceSeconds = graceSeconds;
    const auto r = ReclaimCacheDirectory(dir, policy);
    if (removedEntries) *removedEntries = r.removedEntries;
    if (removedBytes) *removedBytes = r.removedBytes;
    if (keptEntries) *keptEntries = r.keptEntries;
    if (keptBytes) *keptBytes = r.keptBytes;
}

FRUST_PLUGIN_HOST_API void frust_plugin_host_cache_maintenance_stats(uint64_t* runs, uint64_t* removedEntries, uint64_t* removedBytes,
                                                                     uint64_t* keptEntries, uint64_t* keptBytes) {
    auto& c = maintenanceCounters();
    if (runs) *runs = c.runs.load();
    if (removedEntries) *removedEntries = c.removedEntries.load();
    if (removedBytes) *removedBytes = c.removedBytes.load();
    if (keptEntries) *keptEntries = c.keptEntries.load();
    if (keptBytes) *keptBytes = c.keptBytes.load();
}

FRUST_PLUGIN_HOST_API FrustPluginHandle frust_plugin_load(const char* path) {
    // Phase 1: parse + (on cache miss) codegen into a fresh module.
    std::unique_ptr<llvm::LLVMContext> context;
    std::unique_ptr<llvm::Module> module;
    std::string astHash;
    CachedPluginObject cached;
    if (!CompilePluginModule(path, context, module, astHash, &cached)) return nullptr;

    const bool usedCache = !cached.objectBytes.empty();
    const std::string cacheKeyUsed = usedCache ? MakeCacheKey(astHash, state().optLevel, DebugTicksRequested(), state().targetTriple) : std::string();
    FrustPluginHandle handle = LinkPlugin(path, std::move(context), std::move(module), astHash, std::move(cached));
    if (!handle && usedCache) {
        // A cached object that passed the checksum but still failed to link: discard it and compile from source once.
        cacheCounters().rejected++;
        DiscardCacheEntry(cacheKeyUsed);
        std::unique_ptr<llvm::LLVMContext> context2;
        std::unique_ptr<llvm::Module> module2;
        std::string astHash2;
        if (!CompilePluginModule(path, context2, module2, astHash2)) return nullptr;
        return LinkPlugin(path, std::move(context2), std::move(module2), astHash2);
    }
    return handle;
}

FRUST_PLUGIN_HOST_API FrustPluginHandle frust_plugin_load_source(const char* name,
                                                                 const char* sourceText,
                                                                 FrustPluginSourceProvider provider,
                                                                 void* providerUserData) {
    if (!name || !sourceText) {
        reportError("frust_plugin_load_source needs a name and source text");
        return nullptr;
    }
    return frust_plugin_host::loadFromSource(MakeSourceRequest(name, sourceText, provider, providerUserData));
}

FRUST_PLUGIN_HOST_API FrustPluginHandle frust_plugin_reload_source(FrustPluginHandle handle,
                                                                   const char* sourceText,
                                                                   FrustPluginSourceProvider provider,
                                                                   void* providerUserData) {
    if (!handle || !sourceText) return nullptr;
    return frust_plugin_host::reloadFromSource(
        handle, MakeSourceRequest(handle->path, sourceText, provider, providerUserData));
}

FRUST_PLUGIN_HOST_API FrustPluginHandle frust_plugin_load_object(const char* name,
                                                                 const char* manifestJson,
                                                                 const uint8_t* objectBytes,
                                                                 size_t objectSize) {
    if (!name || !name[0]) {
        reportError("frust_plugin_load_object: plugin name is required");
        return nullptr;
    }
    if (!manifestJson || !manifestJson[0]) {
        reportError("refusing to load '" + std::string(name) + "': no plugin manifest provided");
        return nullptr;
    }
    if (!objectBytes || objectSize == 0) {
        reportError("refusing to load '" + std::string(name) + "': empty or null object code buffer");
        return nullptr;
    }

    auto& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.ensureInit()) return nullptr;
    }

    auto parsedManifest = frust_plugin_host::ParseManifestJson(manifestJson, name);
    if (!parsedManifest) {
        reportError("refusing to load '" + std::string(name) + "': manifest failed to parse");
        return nullptr;
    }
    if (!frust_plugin_host::IsCompatible(*parsedManifest)) {
        reportError("refusing to load '" + std::string(name) + "': " +
                    frust_plugin_host::LastIncompatibilityReason());
        return nullptr;
    }

    auto memBuf = llvm::MemoryBuffer::getMemBufferCopy(
        llvm::StringRef(reinterpret_cast<const char*>(objectBytes), objectSize), name);

    auto objOrErr = llvm::object::ObjectFile::createObjectFile(memBuf->getMemBufferRef());
    if (!objOrErr) {
        reportError("refusing to load '" + std::string(name) + "': invalid or corrupt object file (" +
                    llvm::toString(objOrErr.takeError()) + ")");
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(s.mutex);
    const auto hostArch = s.jit->getTargetTriple().getArch();
    const auto objArch = (*objOrErr)->getArch();
    if (objArch != hostArch) {
        reportError("refusing to load '" + std::string(name) + "': object architecture (" +
                    std::string(llvm::Triple::getArchTypeName(objArch)) + ") does not match host (" +
                    std::string(llvm::Triple::getArchTypeName(hostArch)) + ")");
        return nullptr;
    }

    if (!parsedManifest->entryPoints.empty()) {
        std::vector<std::string> foundSymbols;
        for (const auto& sym : (*objOrErr)->symbols()) {
            auto symNameOrErr = sym.getName();
            if (!symNameOrErr) {
                llvm::consumeError(symNameOrErr.takeError());
                continue;
            }
            auto flagsOrErr = sym.getFlags();
            if (!flagsOrErr) {
                llvm::consumeError(flagsOrErr.takeError());
                continue;
            }
            if ((*flagsOrErr) & llvm::object::BasicSymbolRef::SF_Undefined)
                continue;
            std::string sName = symNameOrErr->str();
            if (!sName.empty() && sName[0] == '_')
                foundSymbols.push_back(sName.substr(1));
            foundSymbols.push_back(std::move(sName));
        }
        for (const auto& ep : parsedManifest->entryPoints) {
            if (std::find(foundSymbols.begin(), foundSymbols.end(), ep) == foundSymbols.end()) {
                reportError("refusing to load '" + std::string(name) +
                            "': declared entry point '" + ep + "' is missing from object file");
                return nullptr;
            }
        }
    }

    std::string dylibName = "frust_plugin#" + std::to_string(s.nextPluginId++) + ":" + name;
    auto jdOrErr = s.jit->createJITDylib(dylibName);
    if (!jdOrErr) {
        reportError("failed to create JITDylib for '" + std::string(name) + "'");
        return nullptr;
    }
    llvm::orc::JITDylib& JD = *jdOrErr;
    JD.addToLinkOrder(*s.hostDylib);

    if (auto err = s.jit->addObjectFile(JD, std::move(memBuf))) {
        reportError("JIT object load failed for '" + std::string(name) + "': " + llvm::toString(std::move(err)));
        if (auto rmErr = s.jit->getExecutionSession().removeJITDylib(JD)) {
            llvm::consumeError(std::move(rmErr));
        }
        return nullptr;
    }

    g_lastError.clear();
    auto* handle = new FrustPluginHandleImpl();
    handle->path = name;
    handle->dylibName = dylibName;
    handle->dylib = &JD;
    handle->manifest = std::move(*parsedManifest);
    return handle;
}

FRUST_PLUGIN_HOST_API FrustPluginManifestHandle frust_plugin_get_manifest(FrustPluginHandle handle) {
    if (!handle) return nullptr;
    return frust_plugin_host::WrapManifest(handle->manifest);
}

FRUST_PLUGIN_HOST_API FrustPluginManifestHandle frust_plugin_peek_manifest(const char* path) {
    // Same Phase 1/2 as frust_plugin_load (parse+codegen, then read the
    // embedded manifest global) - but stops there. No compatibility
    // check, no JIT link, no "loading" of any kind - context/module are
    // simply discarded (RAII) once the manifest string is extracted.
    // For a plugin BROWSER that wants to show every discovered plugin's
    // metadata, including an incompatible one (so the user can see
    // why), without committing to loading any of them.
    std::unique_ptr<llvm::LLVMContext> context;
    std::unique_ptr<llvm::Module> module;
    std::string astHash;
    if (!CompilePluginModule(path, context, module, astHash)) return nullptr;

    auto* manifestGV = FindManifestGlobal(*module);
    if (!manifestGV) {
        reportError("no embedded plugin manifest in '" + std::string(path) + "'");
        return nullptr;
    }
    auto manifestJson = ExtractManifestString(*manifestGV);
    if (!manifestJson) {
        reportError("malformed embedded manifest constant in '" + std::string(path) + "'");
        return nullptr;
    }

    auto parsedManifest = frust_plugin_host::ParseManifestJson(*manifestJson, path);
    if (!parsedManifest) {
        reportError("embedded manifest in '" + std::string(path) + "' failed to parse "
            "(see stderr above for the JSON error)");
        return nullptr;
    }
    if (!MergeNodeReflection(*parsedManifest, *module, path)) return nullptr;
    return frust_plugin_host::WrapManifest(std::move(*parsedManifest));
}

FRUST_PLUGIN_HOST_API void frust_plugin_unload(FrustPluginHandle handle) {
    if (!handle) return;
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);

    // Purge any event handlers this plugin registered (during its own
    // on_init, via frust_register_event_handler) before its code goes
    // away - a handler left behind would point into freed JIT code, a
    // real use-after-free the next time that event fired.
    auto ownedIt = s.handlersByPlugin.find(handle);
    if (ownedIt != s.handlersByPlugin.end()) {
        for (auto& owned : ownedIt->second) {
            auto& vec = s.eventHandlers[owned.first];
            vec.erase(std::remove(vec.begin(), vec.end(), owned.second), vec.end());
        }
        s.handlersByPlugin.erase(ownedIt);
    }

    // Same purge for services this plugin registered - a stale service
    // pointer into unloaded JIT code would be a use-after-free for
    // whoever looks it up next.
    auto ownedServicesIt = s.servicesByPlugin.find(handle);
    if (ownedServicesIt != s.servicesByPlugin.end()) {
        for (auto& owned : ownedServicesIt->second) {
            auto svcIt = s.services.find(owned.first);
            // Only erase if the registry still points at what THIS
            // plugin registered - a later plugin may have overwritten
            // it under the same name, and that registration must survive.
            if (svcIt != s.services.end() && svcIt->second == owned.second) {
                s.services.erase(svcIt);
            }
        }
        s.servicesByPlugin.erase(ownedServicesIt);
    }

    if (s.jit && handle->dylib) {
        if (auto err = s.jit->getExecutionSession().removeJITDylib(*handle->dylib)) {
            reportError("unload of '" + handle->path + "' failed: " + llvm::toString(std::move(err)));
        }
    }
    delete handle;
}

FRUST_PLUGIN_HOST_API FrustPluginHandle frust_plugin_reload(FrustPluginHandle handle) {
    if (!handle) return nullptr;
    std::string path = handle->path; // copy before unload deletes the handle

    // AST content hash check (FRUST_LANG_SPEC.md 1.4): was an unconditional
    // unload+load on every call - the full LLVM module recompile + JITDylib
    // teardown/relink cost was paid even when the source hadn't
    // structurally changed since the last successful load (a no-op save,
    // an editor/file-watcher firing the reload twice for one real edit).
    // Parsing here is cheap relative to that; if the freshly-parsed AST
    // hashes the same as what's already loaded, skip the real work
    // entirely and hand back the existing handle untouched.
    {
        std::string reloadText;
        if (frust::ReadFileThroughHost(path, reloadText)) {
            std::istringstream file(reloadText);
            AstArena arena;
            std::vector<std::string> parseErrors;
            Program* prog = ParsePluginSource(file, arena, parseErrors);
            if (prog && parseErrors.empty()) {
                std::string newHash = computeAstHash(*prog);
                auto& s = state();
                std::lock_guard<std::mutex> lock(s.mutex);
                auto it = s.lastAstHashByPath.find(path);
                if (it != s.lastAstHashByPath.end() && it->second == newHash) {
                    return handle; // unchanged - nothing to reload
                }
            }
            // Parse failed or errored: fall through to the real reload path
            // below, which will report the error the normal way.
        }
    }

    frust_plugin_unload(handle);
    FrustPluginHandle newHandle = frust_plugin_load(path.c_str());
    // Was missing entirely - a real (content-changed) reload correctly
    // purged the OLD handle's event/service registrations (unload()
    // above) but never re-created them on the new one, so anything a
    // plugin registered during on_init silently vanished on every real
    // edit-and-reload. frust_plugin_load() itself deliberately does NOT
    // call on_init (a fresh load and a reload have always been distinct
    // operations - a host might want to defer initialization), so this
    // has to happen here, specifically on the reload path.
    if (newHandle) frust_plugin_call_on_init(newHandle);
    return newHandle;
}

FRUST_PLUGIN_HOST_API void* frust_plugin_get_fn(FrustPluginHandle handle, const char* name) {
    if (!handle || !name) return nullptr;
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.jit || !handle->dylib) return nullptr;

    if (const auto cached = handle->fnCache.find(name); cached != handle->fnCache.end())
        return cached->second;

    auto sym = s.jit->lookup(*handle->dylib, name);
    if (!sym) {
        llvm::consumeError(sym.takeError());
        handle->fnCache.emplace(name, nullptr);
        return nullptr;
    }
    void* ptr = sym->toPtr<void*>();
    handle->fnCache.emplace(name, ptr);
    return ptr;
}

FRUST_PLUGIN_HOST_API void frust_plugin_register_host_function(const char* name, void* fn_ptr) {
    if (!name || !name[0]) return;
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.ensureInit()) return;

    auto existing = s.registeredHostFunctions.find(name);
    if (existing != s.registeredHostFunctions.end() && existing->second == fn_ptr)
        return;

    llvm::orc::MangleAndInterner mangle(s.jit->getExecutionSession(), s.jit->getDataLayout());
    auto symName = mangle(name);
    if (existing != s.registeredHostFunctions.end()) {
        if (auto rmErr = s.hostDylib->remove({ symName })) {
            llvm::consumeError(std::move(rmErr));
        }
    }
    auto err = s.hostDylib->define(llvm::orc::absoluteSymbols({
        { symName, llvm::orc::ExecutorSymbolDef(llvm::orc::ExecutorAddr::fromPtr(fn_ptr), llvm::JITSymbolFlags::Exported) }
    }));
    if (err) {
        reportError("failed to register host function '" + std::string(name) + "': " + llvm::toString(std::move(err)));
        return;
    }
    s.registeredHostFunctions[name] = fn_ptr;
}

FRUST_PLUGIN_HOST_API const char* frust_plugin_last_error(void) {
    return g_lastError.c_str();
}

FRUST_PLUGIN_HOST_API int32_t frust_plugin_is_host_function_available(const char* name) {
    if (!name) return 0;
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.ensureInit() || !s.hostDylib) return 0;

    // A real symbol lookup, not just "was register_host_function() ever
    // called with this name" - also true for anything the host process
    // itself exports (the DynamicLibrarySearchGenerator path
    // ensureInit() already wired into hostDylib), matching exactly what
    // an `extern fn` in a plugin would actually resolve against.
    auto sym = s.jit->lookup(*s.hostDylib, name);
    if (!sym) {
        llvm::consumeError(sym.takeError());
        return 0;
    }
    return 1;
}

FRUST_PLUGIN_HOST_API void frust_plugin_host_set_application_identity(const char* appId) {
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.applicationId = appId ? appId : "";
}

FRUST_PLUGIN_HOST_API const char* frust_plugin_host_application_identity(void) {
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.applicationId.c_str();
}

FRUST_PLUGIN_HOST_API void frust_plugin_host_set_optimization_level(int32_t level) {
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.optLevel = (level <= 0) ? 0 : (level == 1 ? 1 : 2);
}

FRUST_PLUGIN_HOST_API int32_t frust_plugin_host_optimization_level(void) {
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.optLevel;
}

FRUST_PLUGIN_HOST_API void frust_plugin_host_set_cache_dir(const char* cacheDir) {
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.cacheDir = cacheDir ? cacheDir : "";
}

FRUST_PLUGIN_HOST_API void frust_plugin_host_clear_cache(void) {
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.compiledCache.clear();
}

FRUST_PLUGIN_HOST_API int64_t frust_plugin_call_on_init(FrustPluginHandle handle) {
    auto* fn = reinterpret_cast<int64_t(*)()>(frust_plugin_get_fn(handle, "on_init"));
    if (!fn) return 0;
    // See g_registeringHandle's declaration - this window is how
    // frust_register_event_handler attributes a registration made
    // during on_init() to this specific plugin.
    FrustPluginHandleImpl* prev = g_registeringHandle;
    g_registeringHandle = handle;
    int64_t result = fn();
    g_registeringHandle = prev;
    return result;
}

FRUST_PLUGIN_HOST_API int64_t frust_plugin_call_on_event(FrustPluginHandle handle, int64_t id, int64_t arg) {
    auto* fn = reinterpret_cast<int64_t(*)(int64_t, int64_t)>(frust_plugin_get_fn(handle, "on_event"));
    if (!fn) return 0;
    // Same ownership-tracking window as frust_plugin_call_on_init - a
    // plugin reacting to one event by subscribing to a new one (or
    // registering a service in response to something happening) is a
    // real, expected pattern, not just a startup-time thing.
    FrustPluginHandleImpl* prev = g_registeringHandle;
    g_registeringHandle = handle;
    int64_t result = fn(id, arg);
    g_registeringHandle = prev;
    return result;
}

FRUST_PLUGIN_HOST_API int64_t frust_plugin_call_on_unload(FrustPluginHandle handle) {
    auto* fn = reinterpret_cast<int64_t(*)()>(frust_plugin_get_fn(handle, "on_unload"));
    return fn ? fn() : 0;
}

FRUST_PLUGIN_HOST_API void frust_fire_event(const char* name, void* payload) {
    if (!name) return;
    // Copy the handler list out under the lock, then call handlers with
    // the lock released - a handler is arbitrary plugin code and could
    // itself call back into this library (e.g. register another
    // handler, or unload a plugin), which would deadlock on a
    // non-recursive std::mutex if held across the calls.
    std::vector<void(*)(void*)> handlersCopy;
    {
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.eventHandlers.find(name);
        if (it != s.eventHandlers.end()) handlersCopy = it->second;
    }
    for (auto* h : handlersCopy) h(payload);
}

FRUST_PLUGIN_HOST_API void frust_register_event_handler(const char* name, void (*handler)(void*)) {
    if (!name || !handler) return;
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.eventHandlers[name].push_back(handler);
    if (g_registeringHandle) {
        s.handlersByPlugin[g_registeringHandle].push_back({name, handler});
    }
}

FRUST_PLUGIN_HOST_API void frust_register_service(const char* name, void* service) {
    if (!name || !service) return;
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.services.count(name)) {
        std::cerr << "frust_plugin_host: service '" << name << "' registered again - "
                   << "replacing the previous registration (last call wins)\n";
    }
    s.services[name] = service;
    if (g_registeringHandle) {
        s.servicesByPlugin[g_registeringHandle].push_back({name, service});
    }
}

FRUST_PLUGIN_HOST_API void* frust_lookup_service(const char* name) {
    if (!name) return nullptr;
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    auto it = s.services.find(name);
    return it != s.services.end() ? it->second : nullptr;
}

} // extern "C"

namespace frust_plugin_host {

FrustPluginHandle loadFromSource(const frust::CompileRequest& request) {
    if (request.sources.empty()) {
        reportError("loadFromSource needs a source");
        return nullptr;
    }
    std::unique_ptr<llvm::LLVMContext> context;
    std::unique_ptr<llvm::Module> module;
    std::string astHash;
    CachedPluginObject cached;
    if (!CompilePluginSource(request, context, module, astHash, &cached)) return nullptr;
    const bool usedCache = !cached.objectBytes.empty();
    const std::string cacheKeyUsed = usedCache ? MakeCacheKey(astHash, state().optLevel, DebugTicksRequested(), state().targetTriple) : std::string();
    FrustPluginHandle handle = LinkPlugin(request.sources.front().name, std::move(context), std::move(module), astHash, std::move(cached));
    if (!handle && usedCache) {
        cacheCounters().rejected++;
        DiscardCacheEntry(cacheKeyUsed);
        std::unique_ptr<llvm::LLVMContext> context2;
        std::unique_ptr<llvm::Module> module2;
        std::string astHash2;
        if (!CompilePluginSource(request, context2, module2, astHash2)) return nullptr;
        return LinkPlugin(request.sources.front().name, std::move(context2), std::move(module2), astHash2);
    }
    return handle;
}

FrustPluginHandle loadFromEnvironment(frust::HostEnvironment& env, const frust::FileCompileRequest& request) {
    frust::CompileRequest compileRequest;
    std::string error;
    if (!frust::MakeCompileRequest(env, request, compileRequest, error)) {
        reportError(error);
        return nullptr;
    }
    return loadFromSource(compileRequest);
}

FrustPluginHandle reloadFromSource(FrustPluginHandle handle, const frust::CompileRequest& request) {
    if (!handle || request.sources.empty()) return nullptr;
    const std::string name = handle->path; // copy before unload deletes the handle
    frust::CompileRequest named = request;
    named.sources.front().name = name;

    // Same "nothing structurally changed" shortcut as frust_plugin_reload,
    // parsing + AST-hashing only without paying for Codegen/LLVM passes.
    {
        AstArena arena;
        frust::CompileResult front;
        if (Program* prog = frust::BuildProgram(named, arena, front)) {
            const std::string newHash = computeAstHash(*prog);
            auto& s = state();
            std::lock_guard<std::mutex> lock(s.mutex);
            const auto it = s.lastAstHashByPath.find(name);
            if (it != s.lastAstHashByPath.end() && it->second == newHash) return handle;
        }
    }

    frust_plugin_unload(handle);
    FrustPluginHandle newHandle = loadFromSource(named);
    if (newHandle) frust_plugin_call_on_init(newHandle);
    return newHandle;
}

} // namespace frust_plugin_host
