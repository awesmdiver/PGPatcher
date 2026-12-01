#include "PGD3D.hpp"
#include "PGDirectory.hpp"
#include "PGGlobals.hpp"
#include "PGModManager.hpp"
#include "PGParams.hpp"
#include "PGPatcher.hpp"
#include "PGPlugin.hpp"
#include "PGRunCache.hpp"
#include "common/BethesdaGame.hpp"
#include "patchers/PatcherMeshGlobalParticleLightsToLP.hpp"
#include "patchers/PatcherMeshPostFixSSS.hpp"
#include "patchers/PatcherMeshPostHairFlowMap.hpp"
#include "patchers/PatcherMeshPostRestoreDefaultShaders.hpp"
#include "patchers/PatcherMeshPreFixMeshLighting.hpp"
#include "patchers/PatcherMeshPreFixTextureSlotCount.hpp"
#include "patchers/PatcherMeshPreStockMarker.hpp"
#include "patchers/PatcherMeshShaderComplexMaterial.hpp"
#include "patchers/PatcherMeshShaderDefault.hpp"
#include "patchers/PatcherMeshShaderTransformParallaxToCM.hpp"
#include "patchers/PatcherMeshShaderTruePBR.hpp"
#include "patchers/PatcherMeshShaderVanillaParallax.hpp"
#include "patchers/PatcherTextureGlobalConvertToHDR.hpp"
#include "patchers/PatcherTextureHookConvertToCM.hpp"
#include "patchers/PatcherTextureHookFixSSS.hpp"
#include "patchers/base/PatcherUtil.hpp"
#include "pgutil/PGMeshPermutationTracker.hpp"
#include "pgutil/PGNIFUtil.hpp"
#include "util/ExceptionHandler.hpp"
#include "util/FileUtil.hpp"
#include "util/StringUtil.hpp"

#include "NifFile.hpp"
#include <CLI/CLI.hpp>
#include <cpptrace/from_current.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/common.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <sstream>
#include <ranges>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <windows.h>

using namespace std;

namespace {
auto getExecutablePath() -> filesystem::path
{
    array<wchar_t, MAX_PATH> buffer {};
    if (GetModuleFileNameW(nullptr, buffer.data(), MAX_PATH) == 0) {
        cerr << "Error getting executable path: " << GetLastError() << "\n";
        exit(1);
    }

    filesystem::path outPath = filesystem::path(buffer.data());

    if (filesystem::exists(outPath)) {
        return outPath;
    }

    cerr << "Error getting executable path: path does not exist\n";
    exit(1);

    return {};
}

void configureDotnetLibDirectory(const filesystem::path& exeDir)
{
    const auto libDir = exeDir / "dotnetlib";
    if (!filesystem::exists(libDir)) {
        return;
    }

    if (SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS) == 0) {
        cerr << "Failed to configure DLL search directories.\n";
        exit(1);
    }

    if (AddDllDirectory(libDir.c_str()) == nullptr) {
        cerr << "Failed to add dotnetlib directory to DLL search path.\n";
        exit(1);
    }
}

struct PGToolsCLIArgs {
    int verbosity = 0;
    bool multithreading = true;
    bool shortcut = false;
    // See PGMeshPermutationTracker::setRelaxWeightValidation's own comment for the full story --
    // this is a pure log-severity toggle for the real, confirmed false positives in the _0/_1
    // weight-variant consistency check (upstream hakasapl/PGPatcher#729). Off by default, matching
    // the real GUI's own current (strict, error-level) behavior exactly -- never changes which
    // meshes get patched or what output gets written either way.
    bool relaxWeightValidation = false;
    // For a caller whose user has logging turned off: no log file, no log folder, and old logs are left alone.
    bool noLogFile = false;

    struct Patch {
        CLI::App* subCommand = nullptr;
        unordered_set<string> patchers;
        filesystem::path source = ".";
        filesystem::path output = "ParallaxGen_Output";
        filesystem::path cfgDir; // optional -- see readProcessingSettings's own comment for why
        bool mapTexturesFromMeshes = false;
        bool highMem = false;
        // Matches the real GUI's own --consider-allmeshes flag (PGPatcher/src/main.cpp:918) and its
        // own default (false, main.cpp:77). Previously this subcommand always passed forceBasePatch=
        // true to patchMeshes() regardless -- meshes with zero real plugin reference (no ARMO/WEAP/
        // etc. record anywhere uses them) got force-patched using their own baked-in textures instead
        // of being skipped like the GUI's own default does. Confirmed live (2026-08-19/20): this was
        // the source of a real ~10,500-file overshoot vs. the director's own fresh GUI run. Left
        // default-off so this subcommand matches the GUI's own conservative default unless a user
        // opts in.
        bool considerAllMeshes = false;
    } Patch;

    // docs/plans/2026-08-19-pgpatcher-load-order-tool.md's own "conflicts" subcommand, for
    // vortex-collection-tools. Runs the SAME populate-file-map -> map-files -> patch-meshes pipeline
    // `patch` does, just in dry-run mode and without ever touching textures -- see this
    // subcommand's own block in mainRunner for why. Same `patcher` list shape as Patch above, but
    // `source`/`output` are named options here rather than positionals -- see that block for why.
    struct Conflicts {
        CLI::App* subCommand = nullptr;
        unordered_set<string> patchers;
        filesystem::path source = ".";
        filesystem::path output = "ParallaxGen_Output";
        filesystem::path cfgDir;
        filesystem::path jsonOutput;
        // Same reasoning as Patch.considerAllMeshes above -- default-off, matching the real GUI's own
        // default, so this dry-run scan reflects what a default-mode `patch` run would actually do.
        bool considerAllMeshes = false;
    } Conflicts;

    struct CheckOutput {
        CLI::App* subCommand = nullptr;
        filesystem::path output;
    } CheckOutput;

    struct GenDiffBlocks {
        CLI::App* subCommand = nullptr;
        filesystem::path original;
        filesystem::path patched;
        filesystem::path output = "PGStock_Output";
    } GenDiffBlocks;
};

// PGPatcher's real GUI never scans every mesh it finds -- it passes a real mesh blocklist/allowlist/
// vanillaBSAList to mapFiles() (PGPatcher/src/main.cpp:575), all sourced from settings.json's own
// `params.processing.*` fields (PGConfig.cpp's own load logic, confirmed by reading it directly --
// this mirrors that parsing exactly, key names included). Neither `conflicts` nor `patch` ever read
// this before -- both called mapFiles({}, {}, {}, {}, ...), completely unfiltered. Confirmed live
// against the director's real ~2000-mod install (2026-08-19): his real blocklist (default patterns
// plus his own added `*\actors\*`/`*loadscreen*`) is why his real GUI's own Mesh Patcher phase
// processes 108,705 meshes while our own unfiltered scan was processing 141,910 -- a ~33,000-mesh
// gap, `*\actors\*` alone accounting for most of it (66,295 loose files in his own Data/meshes/actors
// folder). This isn't just a cosmetic count mismatch: those extra ~33,000 meshes are exactly the
// kind of content (actor/character meshes, LOD, markers, cameras) the real GUI has never needed to
// handle correctly in its own real (non-dry-run) save pipeline, since it always filters them out
// first -- a real, live suspect for the `patch` subcommand's own confirmed indefinite hang (see that
// subcommand's own comment on its still-BSA-excluded PGDirectory construction).
struct PGProcessingSettings {
    vector<wstring> blockList;
    vector<wstring> allowList;
    vector<pair<wstring, PGEnums::TextureType>> textureMaps;
    vector<wstring> vanillaBSAList;
    // Defaults to the same real default the GUI itself falls back to (PGConfig::getDefaultParams)
    // when settings.json has no explicit `allowedmodelrecordtypes` key -- matches real GUI behavior
    // for a mod-manager-fresh settings.json, not just an empty set.
    unordered_set<PGPlugin::ModelRecordType> allowedModelRecTypes = PGPlugin::defaultRecTypeSet();
    // Read for the same reason as everything else in this struct: so PGTools' own logging level
    // reflects the user's real settings.json (params.processing.enabledebuglogging/
    // enabletracelogging) rather than requiring a separate -v/-vv CLI flag every time, matching how
    // the real GUI's own initLogger() is driven entirely by these two settings.json fields.
    bool enableDebugLogging = false;
    bool enableTraceLogging = false;
    bool enableModDevMode = false;
    bool multithread = true;
    // "Only Generate DynDOLOD Files (For PGLite Users)". The GUI only honours it with TruePBR on.
    bool isPGLiteMode = false;
    // True without a settings.json (upstream pgtools' own behaviour); with one, the GUI's setting decides.
    bool shouldPatchShapeData = true;
    PGPlugin::PluginLang pluginLang = PGPlugin::PluginLang::English;
};

// Uses PGPatcher's own settings reader (PGParams, the one the GUI loads settings.json with), so a key the GUI
// learns to read is read the same way here: same slash and case rules for mesh and texture rules, same defaults.
auto readProcessingSettings(const filesystem::path& cfgDir) -> PGProcessingSettings
{
    PGProcessingSettings out;
    if (cfgDir.empty()) {
        return out; // no cfg dir given -- empty lists, i.e. this subcommand's own prior behavior
    }

    nlohmann::json settingsJSON;
    if (!FileUtil::getJSON(cfgDir / "settings.json", settingsJSON)) {
        spdlog::warn("No settings.json found at {} -- mesh blocklist/allowlist/vanillaBSAList will be "
                     "empty, unlike the real GUI.",
                     (cfgDir / "settings.json").string());
        return out;
    }

    if (!settingsJSON.contains("params")) {
        return out;
    }

    PGParams::replaceForwardSlashes(settingsJSON);
    PGParams params;
    params.readJSON(settingsJSON["params"]);

    out.blockList = params.processing.blockList;
    out.allowList = params.processing.allowList;
    out.textureMaps = params.processing.textureMaps;
    out.vanillaBSAList = params.processing.vanillaBSAList;
    out.allowedModelRecTypes = params.processing.allowedModelRecordTypes;
    out.enableDebugLogging = params.processing.enableDebugLogging;
    out.enableTraceLogging = params.processing.enableTraceLogging;
    out.enableModDevMode = params.processing.enableModDevMode;
    out.multithread = params.processing.multithread;
    out.isPGLiteMode = params.processing.isPGLiteMode;
    out.shouldPatchShapeData = params.processing.shouldPatchShapeData;
    out.pluginLang = params.output.pluginLang;

    return out;
}

// The PGPatcher version that wrote an output folder, from the header of its update cache ("PGRC", u32 format
// version, u32 length, version text). Only the PGPatcher program writes that file. Empty when there is none.
auto outputWriterVersion(const filesystem::path& outputDir) -> string
{
    ifstream file(outputDir / PGRunCache::s_cacheFilename, ios::binary);
    array<char, 4> magic {};
    uint32_t formatVersion = 0;
    uint32_t length = 0;
    constexpr uint32_t maxVersionLength = 64;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    if (!file.read(magic.data(), magic.size()) || string(magic.data(), magic.size()) != "PGRC"
        || !file.read(reinterpret_cast<char*>(&formatVersion), sizeof(formatVersion))
        || !file.read(reinterpret_cast<char*>(&length), sizeof(length)) || length == 0 || length > maxVersionLength)
        return { };
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)

    string version(length, '\0');
    if (!file.read(version.data(), length))
        return { };
    return version;
}

// Major, minor and patch of "2.4.1" or "2.4.1-pre3". Zeros for what is not a number.
auto versionNumbers(const string& version) -> array<int, 3>
{
    array<int, 3> numbers {};
    istringstream stream(version);
    for (auto& number : numbers) {
        if (!(stream >> number) || stream.get() != '.')
            break;
    }
    return numbers;
}

constexpr int EXIT_OUTPUT_BLOCKED = 3;

// Looks at the output folder without touching it. Each thing in the way is printed as one line a caller can read:
// "PGOUTPUT newer <version>" and "PGOUTPUT unknown <name>". Returns true when nothing is in the way.
auto reportOutputBlockers(const filesystem::path& outputDir) -> bool
{
    bool isClear = true;
    const auto writer = outputWriterVersion(outputDir);
    if (!writer.empty() && versionNumbers(writer) > versionNumbers(PG_FULL_VERSION)) {
        spdlog::critical("PGOUTPUT newer {}", writer);
        isClear = false;
    }

    for (const auto& name : PGPatcher::unknownOutputEntries(outputDir)) {
        spdlog::critical("PGOUTPUT unknown {}", StringUtil::utf16toUTF8(name.wstring()));
        isClear = false;
    }

    return isClear;
}

// Same values as the real GUI's own initLogger (PGPatcher/src/main.cpp:68-69) -- not shared/
// importable from a common header (checked PGLib first, confirmed GUI-local), so duplicated here
// rather than introducing new cross-target coupling for two constants.
constexpr unsigned MAX_LOG_SIZE = 10490000; // 10 MB
constexpr unsigned MAX_LOG_FILES = 1000;

// Mirrors the real GUI's own initLogger (PGPatcher/src/main.cpp:178-233) as closely as makes sense
// for a CLI tool -- same rotating file sink, same size/count limits, same log-folder cleanup, same
// line format, same debug/trace level semantics (including the asymmetric console-vs-file clamp
// under trace). PGTools previously only ever configured spdlog's own default logger in place
// (console-only, implicit) -- no file sink, no rotation, no stale-log cleanup -- so a real PGTools
// run left no record on disk at all once the terminal scrolled past it, unlike every real GUI run.
//
// With writeLogFile false (--no-log-file) only the console sink is set up. Nothing on disk is created,
// changed or deleted for logging, and the console output is the same.
void initLogger(const filesystem::path& logpath, bool writeLogFile, bool enableDebug, bool enableTrace)
{
    // delete old logs -- same "PGPatcher*.log" match as the GUI's own cleanup, so a PGTools run and
    // a GUI run pointed at the same log folder don't leave each other's stale files behind either.
    if (writeLogFile && filesystem::exists(logpath.parent_path())) {
        try {
            for (const auto& entry : filesystem::directory_iterator(logpath.parent_path())) {
                if (entry.is_regular_file() && entry.path().extension() == ".log"
                    && entry.path().filename().wstring().starts_with(L"PGPatcher")) {
                    filesystem::remove(entry.path());
                }
            }
        } catch (const filesystem::filesystem_error& e) {
            cerr << "Failed to delete old logs: " << e.what() << "\n";
        }
    }

    vector<spdlog::sink_ptr> sinks;
    auto consoleSink = make_shared<spdlog::sinks::stdout_color_sink_mt>();
    sinks.push_back(consoleSink);

    // The file sink creates the log folder and opens the file as soon as it is constructed.
    if (writeLogFile) {
        sinks.push_back(
            make_shared<spdlog::sinks::rotating_file_sink_mt>(logpath.wstring(), MAX_LOG_SIZE, MAX_LOG_FILES));
    }

    auto logger = make_shared<spdlog::logger>("PGTools", sinks.begin(), sinks.end());

    spdlog::register_logger(logger);
    spdlog::set_default_logger(logger);
    spdlog::set_level(spdlog::level::info);
    spdlog::flush_on(spdlog::level::info);

    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");

    if (enableDebug) {
        spdlog::set_level(spdlog::level::debug);
        spdlog::flush_on(spdlog::level::debug);
        spdlog::debug("DEBUG logging enabled");
    }
    if (enableTrace) {
        spdlog::set_level(spdlog::level::trace);
        // Same asymmetric clamp as the GUI: trace-level spam stays in the file only, console
        // output never exceeds debug even when the file sink is capturing full trace detail.
        consoleSink->set_level(spdlog::level::debug);
        spdlog::flush_on(spdlog::level::trace);
        spdlog::trace("TRACE logging enabled");
    }
}

std::vector<std::byte> readFileBytes(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        throw std::runtime_error("Unable to open file: " + StringUtil::utf16toUTF8(path.wstring()));

    const auto size = static_cast<std::streamoff>(file.tellg());
    if (size < 0)
        throw std::runtime_error("Unable to read file: " + StringUtil::utf16toUTF8(path.wstring()));

    file.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<size_t>(size));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    file.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!file)
        throw std::runtime_error("Unable to read file: " + StringUtil::utf16toUTF8(path.wstring()));

    return bytes;
}

bool isNIFFile(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec)
        && StringUtil::toLowerASCIIFast(path.extension().wstring()) == L".nif";
}

/**
 * @brief Checks whether a location is a folder or lies anywhere inside it
 *
 * @param subject Location to check (does not have to exist yet)
 * @param folder Folder to check against
 * @return true The location is the folder itself or one of its descendants
 * @return false The location is somewhere else
 */
bool isPathWithin(const std::filesystem::path& subject,
                  const std::filesystem::path& folder)
{
    std::error_code ec;
    const auto canonicalSubject = std::filesystem::weakly_canonical(subject, ec);
    if (ec)
        return false;

    const auto canonicalFolder = std::filesystem::weakly_canonical(folder, ec);
    if (ec)
        return false;

    // Locations on different roots have no relative path at all.
    const auto relative = canonicalSubject.lexically_relative(canonicalFolder);
    return !relative.empty() && *relative.begin() != "..";
}

/**
 * @brief Writes a copy of a patched mesh whose shapes carry PG_STOCK blocks for everything that differs from the
 * original mesh
 *
 * @param originalFile Unpatched mesh
 * @param patchedFile Patched mesh (left untouched)
 * @param outputFile Where the copy is written
 * @param[in,out] numMarkedShapes Incremented by the number of shapes that received a block
 * @return true The copy was written
 * @return false The meshes could not be processed (reported)
 */
bool markMeshPair(const std::filesystem::path& originalFile,
                  const std::filesystem::path& patchedFile,
                  const std::filesystem::path& outputFile,
                  size_t& numMarkedShapes)
{
    const auto label = StringUtil::utf16toUTF8(patchedFile.wstring());

    std::error_code ec;
    if (std::filesystem::exists(outputFile, ec)
        && (std::filesystem::equivalent(outputFile, patchedFile, ec)
            || std::filesystem::equivalent(outputFile, originalFile, ec))) {
        spdlog::error("{}: the output would overwrite an input mesh, skipping", label);
        return false;
    }

    nifly::NifFile originalNif;
    nifly::NifFile patchedNif;
    try {
        originalNif = PGNIFUtil::loadNIFFromBytes(readFileBytes(originalFile), false);
        patchedNif = PGNIFUtil::loadNIFFromBytes(readFileBytes(patchedFile), false);
    } catch (const std::exception& e) {
        spdlog::error("{}: unable to load the meshes: {}", label, e.what());
        return false;
    }

    const auto numMarked = PatcherMeshPreStockMarker::markPatchedShapes(originalNif, patchedNif, patchedFile.wstring());

    // The blocks keep their order: sorting them can renumber the shapes, which the plugin of the mod addresses by index
    // for its alternate textures. The new blocks simply follow the existing ones.
    std::filesystem::create_directories(outputFile.parent_path(), ec);
    if (patchedNif.Save(outputFile, { .optimize = false, .sortBlocks = false })) {
        spdlog::error("{}: unable to save {}", label, StringUtil::utf16toUTF8(outputFile.wstring()));
        return false;
    }

    // Only shapes of a mesh that was written count.
    numMarkedShapes += numMarked;
    return true;
}

/**
 * @brief Runs the gendiffblocks command
 *
 * @param args Command arguments
 * @return true Every mesh pair was written
 * @return false The arguments were rejected or at least one mesh pair could not be processed (reported)
 */
bool runGenDiffBlocks(const decltype(PGToolsCLIArgs::GenDiffBlocks)& args)
{
    const auto original = std::filesystem::absolute(args.original);
    const auto patched = std::filesystem::absolute(args.patched);
    const auto output = std::filesystem::absolute(args.output);

    if (!std::filesystem::exists(original) || !std::filesystem::exists(patched)) {
        spdlog::critical("The original and the patched path must both exist");
        return false;
    }

    const bool isOriginalFolder = std::filesystem::is_directory(original);
    if (isOriginalFolder != std::filesystem::is_directory(patched)) {
        spdlog::critical("The original and the patched path must both be folders or both be mesh files");
        return false;
    }

    // Original mesh, patched mesh and the path of the output relative to the output folder.
    std::vector<std::tuple<std::filesystem::path, std::filesystem::path, std::filesystem::path>> meshPairs;
    if (!isOriginalFolder) {
        meshPairs.emplace_back(original, patched, patched.filename());
    } else {
        // An output inside an input folder would be taken for input by the next run.
        if (isPathWithin(output, original) || isPathWithin(output, patched)) {
            spdlog::critical(
                "The output folder must not be the original or the patched folder, nor lie inside one of them");
            return false;
        }

        // Every patched mesh with an original counterpart is a pair. A mesh that only exists on one side is reported.
        std::unordered_set<std::wstring> patchedRelPaths;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 patched, std::filesystem::directory_options::skip_permission_denied)) {
            if (!isNIFFile(entry.path()))
                continue;

            const auto relPath = entry.path().lexically_relative(patched);
            patchedRelPaths.insert(StringUtil::toLowerASCIIFast(relPath.wstring()));

            const auto originalFile = original / relPath;
            if (isNIFFile(originalFile)) {
                meshPairs.emplace_back(originalFile, entry.path(), relPath);
            } else {
                spdlog::warn("{} only exists in the patched folder, skipping it",
                             StringUtil::utf16toUTF8(relPath.wstring()));
            }
        }

        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 original, std::filesystem::directory_options::skip_permission_denied)) {
            if (!isNIFFile(entry.path()))
                continue;

            const auto relPath = entry.path().lexically_relative(original);
            if (!patchedRelPaths.contains(StringUtil::toLowerASCIIFast(relPath.wstring()))) {
                spdlog::warn("{} only exists in the original folder, skipping it",
                             StringUtil::utf16toUTF8(relPath.wstring()));
            }
        }
    }

    size_t numWritten = 0;
    size_t numMarkedShapes = 0;
    size_t numFailed = 0;
    for (const auto& [originalFile, patchedFile, relPath] : meshPairs)
        if (markMeshPair(originalFile, patchedFile, output / relPath, numMarkedShapes))
            numWritten++;
        else
            numFailed++;

    spdlog::info("Wrote {} meshes with {} marked shapes to {}",
                 numWritten,
                 numMarkedShapes,
                 StringUtil::utf16toUTF8(output.wstring()));
    if (numFailed)
        spdlog::warn("{} meshes could not be processed", numFailed);

    return numFailed == 0;
}

/**
 * @brief Runs the parsed command
 *
 * @param args Parsed arguments
 * @return Exit code of the process
 */
int mainRunner(PGToolsCLIArgs& args)
{
    // Welcome Message
    spdlog::info("Welcome to PGTools version {}!", PG_FULL_VERSION);

    // Get EXE path
    const auto exePath = getExecutablePath().parent_path();

#if defined(PG_PRERELEASE) && (PG_PRERELEASE > 0)
    // Post test message for test builds
    spdlog::warn("This is an EXPERIMENTAL pre-release build of PGTools");
#endif

    ExceptionHandler::setMainThread();
    ExceptionHandler::setTaskGuard(ExceptionHandler::cppTraceGuard);

    PGMeshPermutationTracker::setRelaxWeightValidation(args.relaxWeightValidation);

    // Check if gendiffblocks subcommand was used
    if (args.GenDiffBlocks.subCommand->parsed())
        return runGenDiffBlocks(args.GenDiffBlocks) ? 0 : 1;

    if (args.CheckOutput.subCommand->parsed()) {
        if (!reportOutputBlockers(filesystem::absolute(args.CheckOutput.output)))
            return EXIT_OUTPUT_BLOCKED;
        spdlog::info("PGOUTPUT ok");
        return 0;
    }

    // Check if patch subcommand was used
    if (args.Patch.subCommand->parsed()) {
        // Get current time to compare later
        auto startTime = chrono::high_resolution_clock::now();
        long long timeTaken = 0;

        args.Patch.source = filesystem::absolute(args.Patch.source);
        args.Patch.output = filesystem::absolute(args.Patch.output);

        // First, before anything is read or written: never build on top of an output that cannot be cleared.
        if (!reportOutputBlockers(args.Patch.output)) {
            spdlog::critical("The old output cannot be cleared, so nothing was built and nothing was deleted.");
            return EXIT_OUTPUT_BLOCKED;
        }

        const auto processingSettings = readProcessingSettings(args.Patch.cfgDir);
        const bool multithreading = args.multithreading && processingSettings.multithread;
        const bool isPGLiteMode = processingSettings.isPGLiteMode && args.Patch.patchers.contains("truepbr");

        // BSA-inclusive scanning RE-ENABLED here after a real investigation (see this repo's own
        // docs -- vortex-collection-tools/docs/reference-pgpatcher-internals.md has the full story).
        // This was reverted earlier in the same session after live testing found what looked like an
        // indefinite hang under multithreading. Root-caused with a debugger: the actual hang was
        // TaskPoolRunner::runTasks() looping forever after an exception (a plain std::filesystem
        // "path too long" error, caused by this session's own overlong scratch-folder test output
        // path, nothing BSA-related) because stop()-ing the pool doesn't unstick tasks that never
        // started. That bug is now fixed at the source (TaskPoolRunner.cpp) -- any future exception,
        // from any cause, fails fast and cleanly instead of hanging, so it's safe to restore BSA
        // inclusion here too. Confirmed live: the real GUI's own build (PGPatcher/src/main.cpp:437)
        // includes BSA content too, and a real ~2000-mod `patch` run with this restored matched the
        // GUI's own file count far more closely than the BSA-excluded version ever could.
        auto bg = BethesdaGame(BethesdaGame::GameType::SkyrimSE, args.Patch.source.parent_path());
        auto pgd = PGDirectory(&bg, args.Patch.output);
        PGGlobals::setPGD(&pgd);
        auto pgd3D = PGD3D();
        PGGlobals::setPGD3D(&pgd3D);

        // Check if GPU needs to be initialized
        if (!pgd3D.initGPU()) {
            spdlog::critical("Failed to initialize GPU. Exiting.");
            return 1;
        }

        if (!pgd3D.initShaders()) {
            spdlog::critical("Failed to initialize internal shaders. Exiting.");
            return 1;
        }

        // Create output directory
        try {
            filesystem::create_directories(args.Patch.output);
        } catch (const filesystem::filesystem_error& e) {
            spdlog::critical("Failed to create output directory: {}", e.what());
            exit(1);
        }

        // If output dir is the same as data dir meshes might get overwritten
        if (filesystem::equivalent(args.Patch.output, pgd.dataPath())) {
            spdlog::critical("Output directory cannot be the same directory as your data folder. "
                             "Exiting.");
            exit(1);
        }

        // delete existing output. A refusal or a failed delete ends the run: carrying on would build on top of the
        // old files (it used to, and then failed much later on the first mesh that already existed).
        if (!PGPatcher::deleteOutputDir())
            return EXIT_OUTPUT_BLOCKED;

        // Plugin initialization -- REQUIRED for mesh-use detection to work AT ALL. Confirmed missing
        // from this subcommand entirely until now, and confirmed live (2026-08-20) via a full traced
        // run: with this missing, PGPlugin::getModelUses() (called from PGDirectory::mapFiles, which
        // populates nifCache.meshUses -- PGPatcher.cpp:427/434) returns EMPTY for every single mesh in
        // the game, because the plugin/ESP model-record cache PGPlugin::populateObjs() builds was
        // simply never populated. That live run: 108,705 meshes scanned, 108,705 hit "no plugin uses"
        // -- 100%, not a subset. This is *why* forceBasePatch was hardcoded true in the first place
        // (without it, `patch` would silently write ZERO patched meshes) -- not because PGTools was
        // being "more thorough" than the GUI's own conservative default, but because it was blind to
        // plugin data altogether and needed forceBasePatch as a workaround. It also means every mesh
        // that DOES have real plugin uses was still being patched using only its own base/default
        // textures (an empty `alternateTextures` map, same as the forced-dummy path) instead of
        // whatever a plugin's own AlternateTextures override actually specifies -- a much bigger,
        // more systemic explanation for real content mismatches than the single-mesh mod-priority
        // finding below. Mirrors the real GUI's own unconditional setup exactly (PGPatcher/src/
        // main.cpp:370-380, called before its own mod-manager init, same ordering used here).
        PGPlugin::initialize(bg, exePath, processingSettings.pluginLang);
        PGPlugin::populateObjs(args.Patch.output / "PGPatcher.esp");

        // Mod manager setup -- REQUIRED for `patch` to make the same mod-priority-aware conflict
        // resolution decisions the real GUI always makes (PGPatcher/src/main.cpp:820-821 -- this is
        // unconditional there, every real run, not something the GUI can skip). Confirmed missing
        // from this subcommand ENTIRELY until now: PGGlobals::isPGMMSet() was false for the whole
        // `patch` pipeline, so every ShaderPatcherMatch's `mod` field (PGPatcher.cpp's getMatches,
        // ~line 794 -- only ever set `if (PGGlobals::isPGMMSet())`) stayed null. sortMatches()
        // (PGPatcher.cpp:193) checks `mod->priority` to pick the winning match on a shader conflict,
        // but with every match's mod null, it fell straight through to its own final tiebreak --
        // alphabetical by JSON config path -- silently ignoring mod priority for the ENTIRE real
        // build pipeline, every single conflict, the whole time. Confirmed as the real, definitive
        // root cause of a live traced example (chickencarcass.nif, 2026-08-19/20): the CLI picked
        // "Faultier's PBR Skyrim AIO 4k" (priority 1215, path starts with "faultier's...") over
        // "Chicken and Chicks PBR" (priority 1258 -- the correct, higher-priority winner, path starts
        // with "pbrchicken...") purely because of alphabetical ordering, not mod priority at all.
        // Mirrors `conflicts`' own identical setup below -- `patch` just never had it.
        auto pgmm = PGModManager(PGModManager::ModManagerType::Vortex);
        PGGlobals::setPGMM(&pgmm);

        nlohmann::json patchModJSON;
        if (!args.Patch.cfgDir.empty()) {
            const auto modListFile = args.Patch.cfgDir / "modrules.json";
            if (FileUtil::getJSON(modListFile, patchModJSON)) {
                pgmm.loadJSON(patchModJSON);
            } else {
                spdlog::warn("No existing modrules.json found at {} -- every mod will read as new "
                             "(default priority), so shader conflicts will not reflect real mod priority.",
                             modListFile.string());
            }
        } else {
            spdlog::warn("No --cfg-dir given -- mod priority is unavailable, so shader conflicts will "
                         "fall back to alphabetical tiebreaking instead of respecting mod priority.");
        }

        pgmm.populateModFileMapVortex(args.Patch.source);

        // Init file map -- BSA-inclusive now too, matching the real GUI. See the comment on this
        // subcommand's own PGDirectory construction above for the full story on why this was
        // reverted and then safely restored.
        pgd.populateFileMap(true, multithreading);

        // The GUI's own pre-flight check.
        if (pgd.isFile("vramroutput.tmp")) {
            spdlog::critical("Please disable VRAMr output mod before running PGPatcher.");
            return 1;
        }

        // Map files -- now applies the real mesh blocklist/allowlist/vanillaBSAList from
        // settings.json (readProcessingSettings's own comment has the full story). This was
        // completely unfiltered before (every {} below), meaning meshes/actors, meshes/lod,
        // meshes/markers etc. all got processed by the real save pipeline that BSA-inclusion alone
        // stalled -- a live suspect for that hang, independent of BSAs entirely.
        pgd.mapFiles(processingSettings.blockList,
                    processingSettings.allowList,
                    processingSettings.textureMaps,
                    processingSettings.vanillaBSAList,
                    multithreading);

        // Split patchers into names and options
        unordered_map<string, unordered_map<string, string>> patcherDefs;
        for (const auto& patcher : args.Patch.patchers) {
            auto openBracket = patcher.find('[');
            auto closeBracket = patcher.find(']');
            if (openBracket == string::npos || closeBracket == string::npos) {
                patcherDefs[patcher] = {};
                continue;
            }

            // Get substring between brackets
            auto options = patcher.substr(openBracket + 1, closeBracket - openBracket - 1);
            // Split options by | into unordered set
            unordered_map<string, string> optionSet;
            for (const auto& option : options | views::split('|')) {
                // check if = in option string
                const auto optionStr = string(option.begin(), option.end());
                const auto eqPos = optionStr.find('=');
                if (eqPos != string::npos) {
                    optionSet[optionStr.substr(0, eqPos)] = optionStr.substr(eqPos + 1);
                    continue;
                }

                optionSet[optionStr] = "";
            }

            // Add to set
            patcherDefs[patcher.substr(0, openBracket)] = optionSet;
        }

        // Create patcher factory -- the real activation decisions (which patchers/pre-patchers/
        // post-patchers get built into this set, and under what conditions) now live in ONE shared
        // place, PGPatcher::buildStandardMeshPatcherSet() (PGLib/src/PGPatcher.cpp), consumed by both
        // this subcommand and the real GUI's own equivalent block. This is a direct structural fix
        // for the literal failure mode all five of tonight's real parity bugs shared: two hand-
        // maintained copies of the same "if (x) { emplace(...) }" logic, with this subcommand's own
        // copy silently missing pieces the GUI's had all along. See that function's own doc comment
        // (PGLib/include/PGPatcher.hpp) for exactly what it does and does NOT cover -- it only
        // decides set membership, not loadOptions()/loadStatics()/shader-hook initialization, which
        // stay each caller's own responsibility below, completely unchanged from before this refactor.
        PGPatcher::ActivePatcherRequest activePatchers;
        activePatchers.fixMeshLighting = patcherDefs.contains("fixmeshlighting");
        activePatchers.parallax = patcherDefs.contains("parallax");
        activePatchers.complexMaterial = patcherDefs.contains("complexmaterial");
        activePatchers.truePBR = patcherDefs.contains("truepbr");
        activePatchers.parallaxToCM = patcherDefs.contains("parallaxtocm");
        activePatchers.restoreDefaultShaders = patcherDefs.contains("restoredefaultshaders");
        activePatchers.fixSSS = patcherDefs.contains("fixsss");
        activePatchers.hairFlowMap = patcherDefs.contains("hairflowmap");
        // fixtextureslotcount kept as its own explicit token for backward compatibility (existing
        // callers may already pass it directly) -- the shared function's own condition already covers
        // the GUI's real auto-activation case (parallax/complexMaterial/truePBR active), so this only
        // matters for a caller wanting it WITHOUT any of those three, which the shared function alone
        // wouldn't trigger.
        auto meshPatchers = PGPatcher::buildStandardMeshPatcherSet(activePatchers);
        // Only add it again if the shared function's own condition (parallax/complexMaterial/
        // truePBR) didn't already add it -- checking the source booleans directly, not the resulting
        // vector's emptiness, since fixMeshLighting can independently populate prePatchers too and
        // would make an empty()-check wrongly skip this when it shouldn't (or double-add when it's
        // already there -- either way, checking the real source condition is the only correct test).
        if (patcherDefs.contains("fixtextureslotcount")
            && !(activePatchers.parallax || activePatchers.complexMaterial || activePatchers.truePBR)) {
            meshPatchers.prePatchers.emplace_back(PatcherMeshPreFixTextureSlotCount::factory());
        }

        // Caller-specific option-loading and shader-hook initialization -- deliberately NOT part of
        // the shared function above (see its own doc comment for why). Unchanged from before this
        // refactor, still gated on the exact same conditions.
        if (patcherDefs.contains("complexmaterial")) {
            PatcherMeshShaderComplexMaterial::loadOptions(patcherDefs["complexmaterial"]);
        }
        if (patcherDefs.contains("truepbr")) {
            PatcherMeshShaderTruePBR::loadStatics(pgd.pbrJSONs(), multithreading);
            PatcherMeshShaderTruePBR::loadOptions(true, processingSettings.enableModDevMode);
            PatcherMeshShaderTruePBR::loadOptions(patcherDefs["truepbr"]);
        }
        PatcherMeshPreStockMarker::loadOptions(isPGLiteMode);
        if (patcherDefs.contains("parallaxtocm")) {
            PatcherTextureHookConvertToCM::initShader();
        }
        if (patcherDefs.contains("fixsss")) {
            PatcherTextureHookFixSSS::initShader();
        }

        // PGTools-only capability -- no GUI equivalent at all (confirmed via a full grep of
        // PGPatcher/src/main.cpp, zero references), so it stays here rather than in the shared
        // function, same as before this refactor.
        if (patcherDefs.contains("particlelightstolp")) {
            meshPatchers.globalPatchers.emplace_back(PatcherMeshGlobalParticleLightsToLP::factory());
        }

        PatcherUtil::PatcherTextureSet texPatchers;
        if (patcherDefs.contains("converttohdr")) {
            PatcherTextureGlobalConvertToHDR::initShader();

            texPatchers.globalPatchers.emplace_back(PatcherTextureGlobalConvertToHDR::factory());
            PatcherTextureGlobalConvertToHDR::loadOptions(patcherDefs["converttohdr"]);
        }

        PGPatcher::loadPatchers(meshPatchers, texPatchers);

        // As the GUI does before patching: mods that modrules.json has never seen, and that bring something to
        // patch, are switched on and ranked above the others.
        pgd.waitForCMClassification();
        pgd.waitForMeshMapping();
        pgmm.updateStateFromModlist(false);

        // The same arguments as the GUI's own call: its record types, its BodySlide ShapeData switch and its
        // "only DynDOLOD files" (PGLite) mode.
        PGPatcher::patchMeshes(multithreading,
                               args.Patch.considerAllMeshes,
                               processingSettings.allowedModelRecTypes,
                               true,
                               false,
                               processingSettings.shouldPatchShapeData,
                               isPGLiteMode,
                               { },
                               { },
                               patcherDefs.contains("recalculatebounds"));
        PGPatcher::patchTextures(multithreading);

        // Saving plugins / diff JSON -- REQUIRED, confirmed missing entirely until now. This
        // subcommand never called PGPlugin::savePlugin() or saved ParallaxGen_Diff.json at all, so a
        // real `patch` run's output directory was always missing PGPatcher.esp/PG_1.esp/PG_2.esp
        // (whatever new plugin records any patcher created, e.g. new AlternateTextures entries, were
        // computed in memory and then silently discarded) and ParallaxGen_Diff.json (the per-mesh
        // CRC32 diff log). Mirrors the real GUI's own finalization exactly (PGPatcher/src/main.cpp:
        // 661-726) -- wait for the async file-saver queue to finish, bail if nothing was generated,
        // then save plugins before saving the diff log. PGTools has no --esm-all/--no-esm flags of
        // its own, so this always uses the GUI's own default (ESMMode::PGPatcherOnly).
        if (PGGlobals::fileSaver().isWorking()) {
            spdlog::info("Waiting for files to finish saving...");
            PGGlobals::fileSaver().waitForCompletion();
        }
        // A failed patch pass saves no plugin, as in the GUI. main() logs the reason and returns 1.
        if (ExceptionHandler::hasException())
            return 1;

        if (PGPatcher::isOutputEmpty() && !PGPlugin::hasModifiedRecords()) {
            spdlog::warn("Output directory is empty. No files were generated.");
        } else {
            spdlog::info("Saving Plugins");
            PGPlugin::savePlugin(args.Patch.output, PGPlugin::ESMMode::PGPatcherOnly);

            if (isPGLiteMode) {
                // PGPatcher_Stock.json, as the GUI writes it (PGPatcher/src/main.cpp, "SAVING PLUGINS"). The
                // dynamic cubemap is deployed below, not generated, so it is not listed.
                vector<filesystem::path> generatedTextures;
                const auto texturesDir = args.Patch.output / "textures";
                if (filesystem::is_directory(texturesDir)) {
                    for (const auto& entry : filesystem::recursive_directory_iterator(texturesDir)) {
                        if (!entry.is_regular_file())
                            continue;

                        const filesystem::path relPath = StringUtil::toLowerASCII(
                            entry.path().lexically_relative(args.Patch.output).wstring());
                        if (relPath != PatcherMeshShaderComplexMaterial::s_dynCubemapPath)
                            generatedTextures.push_back(relPath);
                    }
                }
                PGPlugin::saveStockRecords(args.Patch.output, generatedTextures);
                pgd.addGeneratedFile(PGPlugin::stockRecordsFile);
            }
        }

        // Finalize step
        if (patcherDefs.contains("particlelightstolp")) {
            PatcherMeshGlobalParticleLightsToLP::finalize();
        }

        // Check if dynamic cubemap file is needed
        if (args.Patch.patchers.contains("complexmaterial")
            && !patcherDefs["complexmaterial"].contains("disable_dyncubemap")) {
            // Install default cubemap file if needed
            static const filesystem::path dynCubeMapPath = "textures/cubemaps/dynamic1pxcubemap_black.dds";

            spdlog::info("Installing default dynamic cubemap file");

            // Create Directory
            const filesystem::path outputCubemapPath = args.Patch.output / dynCubeMapPath.parent_path();
            filesystem::create_directories(outputCubemapPath);

            const filesystem::path assetPath = filesystem::path(exePath) / "assets/dynamic1pxcubemap_black.dds";
            const filesystem::path outputPath = filesystem::path(args.Patch.output) / dynCubeMapPath;

            // Move File
            filesystem::copy_file(assetPath, outputPath, filesystem::copy_options::overwrite_existing);
        }

        // Save diff json -- see the "Saving plugins / diff JSON" comment above for why this is here
        // at all. Matches the GUI's own ordering (diff JSON saved last, after plugins and the
        // cubemap asset deploy).
        const auto diffJSON = PGPatcher::diffJSON();
        if (!diffJSON.empty()) {
            const filesystem::path diffJSONPath = args.Patch.output / "ParallaxGen_Diff.json";
            FileUtil::saveJSON(diffJSONPath, diffJSON, true);
            pgd.addGeneratedFile("ParallaxGen_Diff.json");
        }

        const auto endTime = chrono::high_resolution_clock::now();
        timeTaken += chrono::duration_cast<chrono::seconds>(endTime - startTime).count();

        spdlog::info("PGPatcher took {} seconds to complete", timeTaken);
    }

    // Check if conflicts subcommand was used (docs/plans/2026-08-19-pgpatcher-load-order-tool.md,
    // vortex-collection-tools). Runs the SAME populate-file-map -> map-files -> patch-meshes
    // pipeline `patch` above does -- PGModManager's conflicts/shaders/isNew state is a genuine
    // byproduct of the real shader-matching pass (getMatches, PGPatcher.cpp), not a cheap file-path
    // diff, so there's no shortcut around running it for real. Two deliberate differences from
    // `patch`: (1) patchMeshes runs with dryRun=true (PGPatcher.hpp/.cpp) so no patched mesh ever
    // gets written to disk -- matching data is fully populated well before any write would happen;
    // (2) patchTextures is never called at all -- confirmed by reading patchDDS's full body that it
    // never touches PGModManager/getMatches, so it contributes nothing here and is the single most
    // expensive part of a real patch run (full DDS decode/GPU passes/re-encode).
    if (args.Conflicts.subCommand->parsed()) {
        args.Conflicts.source = filesystem::absolute(args.Conflicts.source);
        args.Conflicts.output = filesystem::absolute(args.Conflicts.output);

        // Same real-BethesdaGame requirement as `patch` above -- see that block's own comment for
        // the full reasoning (BSA inclusion needs a real m_bg, the raw-path constructor always left
        // it null).
        auto bg = BethesdaGame(BethesdaGame::GameType::SkyrimSE, args.Conflicts.source.parent_path());
        auto pgd = PGDirectory(&bg, args.Conflicts.output);
        PGGlobals::setPGD(&pgd);
        auto pgd3D = PGD3D();
        PGGlobals::setPGD3D(&pgd3D);

        // GPU/shader init is needed for MESH patching too, not just textures -- confirmed by
        // reading `patch`'s own setup above, which does this before ever touching the file map.
        if (!pgd3D.initGPU()) {
            spdlog::critical("Failed to initialize GPU. Exiting.");
            exit(1);
        }
        if (!pgd3D.initShaders()) {
            spdlog::critical("Failed to initialize internal shaders. Exiting.");
            exit(1);
        }

        // create_directories() before equivalent() -- filesystem::equivalent() THROWS if either
        // path doesn't exist yet (confirmed: not just returns false), so the output dir must exist
        // on disk before this check is safe to run, same reason `patch` above creates it first.
        // Creating an empty directory is harmless even though nothing ever gets written inside it.
        filesystem::create_directories(args.Conflicts.output);

        if (filesystem::equivalent(args.Conflicts.output, pgd.dataPath())) {
            spdlog::critical("Output directory cannot be the same directory as your data folder. Exiting.");
            exit(1);
        }

        // Deliberately NO deleteOutputDir() call, unlike `patch` above -- this subcommand never
        // writes to output at all (dryRun=true skips the one real disk-write site entirely), so it
        // must absolutely never delete a real prior patch run's output just to compute conflicts.

        // Plugin initialization -- same real gap as `patch`'s own identical block above (see that
        // comment for the full story): without this, every mesh reads as having zero plugin uses,
        // so this subcommand's own conflict/shader data would never reflect real plugin-driven
        // AlternateTextures overrides, just each mesh's own base textures. Mirrors the real GUI's own
        // unconditional setup exactly (PGPatcher/src/main.cpp:370-380).
        const auto processingSettings = readProcessingSettings(args.Conflicts.cfgDir);
        const bool multithreading = args.multithreading && processingSettings.multithread;

        PGPlugin::initialize(bg, exePath, processingSettings.pluginLang);
        PGPlugin::populateObjs(args.Conflicts.output / "PGPatcher.esp");

        // Mod manager setup -- Vortex only for now. The director's own real install (this
        // subcommand's own test target) is Vortex; MO2 support (PGModManager::populateModFileMapMO2)
        // is a real, cheap follow-up but wasn't wired up here since there's no real MO2 install to
        // verify it against, and this task's own instruction is to test against real data before
        // committing, not ship an unverified code path.
        auto pgmm = PGModManager(PGModManager::ModManagerType::Vortex);
        PGGlobals::setPGMM(&pgmm);

        nlohmann::json modJSON;
        const auto modListFile = args.Conflicts.cfgDir / "modrules.json";
        if (FileUtil::getJSON(modListFile, modJSON)) {
            pgmm.loadJSON(modJSON);
        } else {
            spdlog::warn("No existing modrules.json found at {} -- every mod will read as new.", modListFile.string());
        }

        pgmm.populateModFileMapVortex(args.Conflicts.source);

        // Init file map -- includes BSA-packed files now, matching the real GUI's own behavior
        // (`patch` above now does too). Every mod whose shader config (e.g. a TruePBR
        // pbrnifpatcher/*.json) ships packed inside a BSA rather than as loose files was previously
        // invisible to conflict detection entirely, and now isn't.
        pgd.populateFileMap(true);

        // Map files -- now applies the real mesh blocklist/allowlist/vanillaBSAList too, matching
        // the real GUI exactly (readProcessingSettings's own comment has the full story). Confirmed
        // live this was the source of a real mesh-count mismatch against the director's own real
        // PGPatcher run (141,910 unfiltered vs. his real 108,705 after his own blocklist, mostly his
        // added `*\actors\*` entry) -- this was never about BSAs at all, a separate pre-existing gap.
        pgd.mapFiles(processingSettings.blockList,
                    processingSettings.allowList,
                    processingSettings.textureMaps,
                    processingSettings.vanillaBSAList,
                    multithreading);

        // Register only the requested shader (+ shader-transform) patchers. Deliberately simpler
        // than `patch`'s own patcherDefs mechanism -- no per-patcher bracket-syntax options parsing,
        // since conflict detection only needs each patcher ACTIVE (so it contributes matches), not
        // its output tuned; every patcher below loads with its own default options.
        //
        // Same shared PGPatcher::buildStandardMeshPatcherSet() `patch` above now uses -- see that
        // function's own doc comment (PGLib/include/PGPatcher.hpp) for what it covers. This
        // subcommand never activates fixMeshLighting/restoreDefaultShaders/fixSSS/hairFlowMap (no
        // pre-existing behavior to preserve there -- conflict detection never needed post-patchers,
        // dry-run purpose predates this refactor), so those stay false/default here, unchanged from
        // before.
        PGPatcher::ActivePatcherRequest activePatchers;
        activePatchers.parallax = args.Conflicts.patchers.contains("parallax");
        activePatchers.complexMaterial = args.Conflicts.patchers.contains("complexmaterial");
        activePatchers.truePBR = args.Conflicts.patchers.contains("truepbr");
        activePatchers.parallaxToCM = args.Conflicts.patchers.contains("parallaxtocm");
        auto meshPatchers = PGPatcher::buildStandardMeshPatcherSet(activePatchers);

        // Caller-specific option-loading and shader-hook initialization -- same reasoning as `patch`
        // above, unchanged from before this refactor.
        if (args.Conflicts.patchers.contains("complexmaterial")) {
            unordered_map<string, string> complexMaterialOptions;
            PatcherMeshShaderComplexMaterial::loadOptions(complexMaterialOptions);
        }
        if (args.Conflicts.patchers.contains("truepbr")) {
            PatcherMeshShaderTruePBR::loadStatics(pgd.pbrJSONs(), multithreading);
            unordered_map<string, string> truePBROptions;
            PatcherMeshShaderTruePBR::loadOptions(truePBROptions);
        }
        if (args.Conflicts.patchers.contains("parallaxtocm")) {
            PatcherTextureHookConvertToCM::initShader();
        }

        // Empty -- patchTextures is never called, so no texture patchers are ever needed.
        const PatcherUtil::PatcherTextureSet texPatchers;
        PGPatcher::loadPatchers(meshPatchers, texPatchers);

        // checkAllowedRecTypes=true + the real allowedModelRecTypes, matching the real GUI's own call
        // (see `patch` subcommand's own identical comment above) -- previously always false/empty
        // here too, silently ignoring the allowedmodelrecordtypes setting.json field.
        // All record types, whatever the PGLite setting says: the ranking this scan feeds (modrules.json) also
        // orders the mods PGLite patches in game, so every conflict has to show. The ShapeData switch is honoured.
        PGPatcher::patchMeshes(multithreading,
                               args.Conflicts.considerAllMeshes,
                               processingSettings.allowedModelRecTypes,
                               true,
                               false,
                               processingSettings.shouldPatchShapeData,
                               false,
                               { },
                               { },
                               false,
                               true);

        // Serialize PGModManager's full mod list -- the NEW contract this subcommand exists to
        // provide (getJSON() on PGModManager is the modrules.json SAVE format -- priority/enabled/
        // meshesignored only -- used elsewhere for a different real purpose, deliberately not reused
        // here).
        auto result = nlohmann::json::array();
        for (const auto& mod : pgmm.modsByPriority()) {
            auto modJson = nlohmann::json::object();
            modJson["name"] = StringUtil::utf16toUTF8(mod->name);
            modJson["isNew"] = mod->isNew;
            modJson["priority"] = mod->priority;
            modJson["enabled"] = mod->isEnabled;
            modJson["areMeshesIgnored"] = mod->areMeshesIgnored;
            modJson["hasMeshes"] = mod->hasMeshes;

            auto shaders = nlohmann::json::array();
            for (const auto& shader : mod->shaders) {
                shaders.push_back(PGEnums::strFromShader(shader));
            }
            modJson["shaders"] = shaders;

            auto conflicts = nlohmann::json::array();
            for (const auto& conflictMod : mod->conflicts) {
                conflicts.push_back(StringUtil::utf16toUTF8(conflictMod->name));
            }
            modJson["conflicts"] = conflicts;

            // Additive fields for BodySlide ShapeData (vortex-collection-tools reads them, older readers ignore
            // them): the game never loads those meshes, so a mod that only holds them has nothing to rank and a
            // conflict that only arises on them is noise. `conflicts` itself stays complete.
            modJson["onlyShapeData"] = mod->hasMeshes && !mod->hasNonShapeDataMeshes;

            auto shapeDataConflicts = nlohmann::json::array();
            for (const auto& conflictMod : mod->conflicts) {
                if (!mod->nonShapeDataConflicts.contains(conflictMod))
                    shapeDataConflicts.push_back(StringUtil::utf16toUTF8(conflictMod->name));
            }
            modJson["shapeDataConflicts"] = shapeDataConflicts;

            result.push_back(modJson);
        }

        if (!args.Conflicts.jsonOutput.empty()) {
            ofstream out(args.Conflicts.jsonOutput);
            out << result.dump(2);
            spdlog::info("Wrote conflicts JSON ({} mods) to {}", result.size(), args.Conflicts.jsonOutput.string());
        } else {
            cout << result.dump(2) << "\n";
        }
    }

    return 0;
}

void addArguments(CLI::App& app,
                  PGToolsCLIArgs& args)
{
    // Logging
    app.add_flag("-v",
                 args.verbosity,
                 "Verbosity level -v for DEBUG data or -vv for TRACE data "
                 "(warning: TRACE data is very verbose)");
    // Real, separate, pre-existing bug found live (2026-08-19): CLI11's add_flag on a bool just sets
    // the bound variable to true whenever the flag is present -- it does not infer "disable" from the
    // flag's own name. Since args.multithreading already defaults to true, passing --no-multithreading
    // was a complete no-op the entire time this flag has existed -- confirmed via a live debugger
    // stack trace showing the "single-threaded" repro was still running the full 22-thread
    // TaskPoolRunner path. The `{false}` suffix is CLI11's own real syntax for "set to this value when
    // the flag is passed" -- this is what actually wires --no-multithreading to its own stated meaning.
    app.add_flag("--no-multithreading{false}", args.multithreading, "Disable multithreading");
    app.add_flag("--shortcut",
                 args.shortcut,
                 "Keep pgtools running at the end (useful if you are running not in a terminal directly)");
    app.add_flag("--no-log-file",
                 args.noLogFile,
                 "Write no log file: no log folder is created and existing logs are left alone. Console output is "
                 "unchanged.");
    app.add_flag("--relax-weight-validation",
                 args.relaxWeightValidation,
                 "Log _0/_1 weight-variant mesh mismatches as warnings instead of errors -- does not "
                 "change what gets patched, only how these known-false-positive-prone checks are "
                 "logged (see hakasapl/PGPatcher#729)");

    args.Patch.subCommand = app.add_subcommand("patch", "Patch meshes");
    args.Patch.subCommand->add_option("patcher", args.Patch.patchers, "List of patchers to use")
        ->required()
        ->delimiter(',');
    // `--source`/`--output` named options, REPLACING the positional `source`/`output` this
    // subcommand used to declare -- confirmed live (docs/plans/2026-08-19-pgpatcher-load-order-
    // tool.md, vortex-collection-tools) that CLI11 does not reliably bind those positionals once the
    // preceding delimited-unordered_set "patcher..." positional is present: `pgtools patch truepbr
    // C:/temp/src` silently left source at its "." default rather than binding the path given, so
    // in practice the positional form never worked with real values anyway -- only the zero-extra-
    // args invocation (`patch truepbr`, both defaults) ever actually worked. Named options sidestep
    // the ambiguity entirely, same fix already proven on the `conflicts` subcommand. (A prior attempt
    // at declaring BOTH a `--output` named option AND a positional also named "output" side by side
    // crashed the built exe outright, even on plain `--help` -- reverted; don't reintroduce that
    // combination.)
    args.Patch.subCommand->add_option("--source", args.Patch.source, "Source directory")->default_str(".");
    args.Patch.subCommand->add_option("--output", args.Patch.output, "Output directory")
        ->default_str("ParallaxGen_Output");
    // Optional, not required -- unlike `conflicts`, `patch` predates this whole item and existing
    // callers (vortex-collection-tools' own /build route, before this change) don't pass it. Missing
    // this just means the real mesh blocklist/allowlist/vanillaBSAList never get read, matching this
    // subcommand's own prior behavior exactly -- never a hard failure for omitting it.
    args.Patch.subCommand->add_option(
        "--cfg-dir",
        args.Patch.cfgDir,
        "Directory containing settings.json (PGPatcher's own cfg folder) -- optional, used to read the real mesh "
        "blocklist/allowlist/vanillaBSAList so this matches what the real GUI actually scans");
    args.Patch.subCommand->add_flag("--high-mem", args.Patch.highMem, "High memory usage mode (default: false)");
    // Same flag name/help text as the real GUI's own option (PGPatcher/src/main.cpp:918) -- default
    // off, matching the GUI's own default (considerAllMeshes=false, main.cpp:77).
    args.Patch.subCommand->add_flag("--consider-allmeshes",
                                    args.Patch.considerAllMeshes,
                                    "Consider all meshes, even those not in plugins, for patching");

    args.Conflicts.subCommand = app.add_subcommand(
        "conflicts",
        "Compute mod conflict/new-mod status (PGModManager's own state) without writing any patched output");
    // NOTE: source/output are named options here, NOT positionals like `patch`'s own "source
    // output" pair above -- confirmed live that CLI11 does not reliably reserve trailing positional
    // slots after this project's own delimited-unordered_set "patcher..." positional (the SAME
    // shape `patch` uses): `pgtools patch truepbr C:/temp/src` leaves `source` at its "." default
    // rather than binding "C:/temp/src", reproduced with `patch` itself, not just this new
    // subcommand -- an apparent pre-existing bug in how `patch`'s own CLI is invoked, out of scope
    // to fix here. Named options sidestep the ambiguity entirely rather than inheriting it.
    args.Conflicts.subCommand
        ->add_option("patcher", args.Conflicts.patchers, "List of shader patchers to consider for conflicts")
        ->required()
        ->delimiter(',');
    args.Conflicts.subCommand
        ->add_option("--source", args.Conflicts.source, "Source directory (Vortex deployment / game Data folder)")
        ->required();
    args.Conflicts.subCommand
        ->add_option("--output",
                     args.Conflicts.output,
                     "Output directory (never written to by this subcommand, but still required by the underlying "
                     "directory scanner -- must not be the same directory as --source)")
        ->default_str("ParallaxGen_Output");
    args.Conflicts.subCommand
        ->add_option(
            "--cfg-dir", args.Conflicts.cfgDir, "Directory containing modrules.json (PGPatcher's own cfg folder)")
        ->required();
    args.Conflicts.subCommand->add_option(
        "--json-output", args.Conflicts.jsonOutput, "Write the resulting JSON to this file instead of stdout");
    args.Conflicts.subCommand->add_flag("--consider-allmeshes",
                                        args.Conflicts.considerAllMeshes,
                                        "Consider all meshes, even those not in plugins, for patching");

    args.CheckOutput.subCommand = app.add_subcommand(
        "checkoutput",
        "Say whether patch could clear an output folder. Reads only. Exit code 0 when it could, 3 when it could not.");
    args.CheckOutput.subCommand->add_option("--output", args.CheckOutput.output, "Output directory")->required();

    args.GenDiffBlocks.subCommand = app.add_subcommand("gendiffblocks",
                                                       "Record the stock state of pre-patched meshes in PG_STOCK extra "
                                                       "data blocks, so that PGPatcher can patch them from stock");
    args.GenDiffBlocks.subCommand
        ->add_option("original", args.GenDiffBlocks.original, "Original (unpatched) mesh file or folder")
        ->required();
    args.GenDiffBlocks.subCommand->add_option("patched", args.GenDiffBlocks.patched, "Patched mesh file or folder")
        ->required();
    args.GenDiffBlocks.subCommand
        ->add_option("output",
                     args.GenDiffBlocks.output,
                     "Output folder that receives the patched meshes with their PG_STOCK blocks")
        ->default_str("PGStock_Output");
}
}

auto main(int argC,
          char** argV) -> int
{
// Block until enter only in debug mode
#ifdef _DEBUG
    cout << "Press ENTER to start (DEBUG mode)...";
    cin.get();
#endif

    SetConsoleOutputCP(CP_UTF8);

    const auto exePath = getExecutablePath().parent_path();
    configureDotnetLibDirectory(exePath);

    // CLI Arguments
    PGToolsCLIArgs args;
    CLI::App app {"PGTools: A collection of tools for ParallaxGen"};
    addArguments(app, args);

    // Parse CLI Arguments (this is what exits on any validation issues)
    CLI11_PARSE(app, argC, argV);

    // Initialize Logger -- mirrors the real GUI's own initLogger (see that function's own comment
    // above for the full story). Reuses readProcessingSettings() (already reads this same
    // settings.json for the mesh blocklist/allowlist/etc elsewhere in this file) rather than
    // hand-rolling a second JSON parse just for these two fields. Whichever subcommand was actually
    // invoked determines which --cfg-dir to read; if neither subcommand has a cfg-dir (or none was
    // given at all), readProcessingSettings() already degrades gracefully to false/false, same as
    // every other field it reads.
    filesystem::path logCfgDir;
    if (args.Patch.subCommand->parsed()) {
        logCfgDir = args.Patch.cfgDir;
    } else if (args.Conflicts.subCommand->parsed()) {
        logCfgDir = args.Conflicts.cfgDir;
    }
    const auto logProcessingSettings = readProcessingSettings(logCfgDir);

    // Combined with the existing -v/-vv CLI flags rather than replacing them -- either one turning
    // on debug/trace is enough, so a caller can still force verbosity without needing settings.json,
    // while a real settings.json with logging already enabled elevates PGTools' own log to match
    // without requiring the caller to also pass -v/-vv.
    const bool enableDebug = args.verbosity >= 1 || logProcessingSettings.enableDebugLogging;
    const bool enableTrace = args.verbosity >= 2 || logProcessingSettings.enableTraceLogging;

    initLogger(exePath / "log" / "PGPatcher.log", !args.noLogFile, enableDebug, enableTrace);

    // Main Runner (Catches all exceptions)
    int returnCode = 0;
    CPPTRACE_TRY { returnCode = mainRunner(args); }
    CPPTRACE_CATCH(const exception& e)
    {
        ExceptionHandler::setException(e, cpptrace::from_current_exception().to_string());
    }

    if (ExceptionHandler::hasException()) {
        ExceptionHandler::throwExceptionOnMainThread();
        returnCode = 1;
    }

    if (args.shortcut) {
        cout << "Press ENTER to exit...";
        cin.get();
    }

    return returnCode;
}
