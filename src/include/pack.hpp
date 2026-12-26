#pragma once

#include "archive_io.hpp"

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace flapi {

class PackError : public std::runtime_error {
public:
    explicit PackError(const std::string& m) : std::runtime_error(m) {}
};

enum class MacOSPackMode {
    // Default on macOS: overwrite the reserved __FLAPI/__bundle Mach-O
    // section in place and re-`codesign`. Produces notarisable output.
    kReservedSegment,
    // Legacy: append the archive after __LINKEDIT (the
    // Linux/Windows path). Result is *not* notarisable -- ad-hoc
    // signing only. Kept for compatibility / debugging.
    kAppend,
};

struct PackOptions {
    // Bundle files even when their relative path matches the default
    // secret-exclude list. Intended for tests; production users must
    // not flip this.
    bool allow_secrets = false;

    // mtime stamped on every archive entry. nullopt resolves to the
    // SOURCE_DATE_EPOCH environment variable if set, else 0. Set
    // explicitly to make tests deterministic.
    std::optional<std::int64_t> source_date_epoch;

    // Override the source binary whose host bytes get copied into
    // `out_path` before the archive is appended. Defaults to
    // `GetSelfPath()`. Tests use this to feed a small fake host
    // binary -- avoiding the cost of copying the multi-GB
    // sanitiser-instrumented test binary on every test case.
    std::optional<std::filesystem::path> host_binary_override;

    // macOS-only: which packaging mode to use. Defaults to
    // kReservedSegment (notarisable). On Linux/Windows builds this
    // field is ignored.
    MacOSPackMode macos_mode = MacOSPackMode::kReservedSegment;

    // Re-sign the output via `codesign` after writing. Only honoured
    // on Darwin (silent no-op elsewhere). Defaults to true; tests set
    // this to false to skip the codesign call.
    bool codesign = true;

    // A filled DuckDB extension directory to embed under kBundledExtensionsPrefix.
    // The packed binary uses it as its extension directory and starts offline.
    std::optional<std::filesystem::path> extensions_dir;

    // External dashboard UI assets directory to embed under `ui-assets/` when
    // configured outside `in_dir`.
    std::optional<std::filesystem::path> extra_ui_assets_dir;

    // Paths (relative to `in_dir`, forward slashes) or globs NOT to bundle:
    // `--exclude <glob>` plus the configured DuckLake metadata/data paths.
    // `*` stays within a path segment, `**` crosses them, `?` is one character; a
    // pattern without `/` also matches a bare file or directory name at any
    // depth, and a match on a directory excludes everything below it.
    // kDefaultPackExcludes are always applied on top.
    std::vector<std::string> exclude_globs;
};

// Never bundled: a DuckLake catalog and the database of native caches are runtime state (the
// bundle is read-only and nothing ever opens these from it), and often the largest thing in the tree.
inline const std::vector<std::string>& DefaultPackExcludes() {
    static const std::vector<std::string> defaults{"*.ducklake", "*.ducklake.wal", "*.ducklake.files",
                                                   "flapi_cache.db", "flapi_cache.db.*"};
    return defaults;
}

// Whether `rel_path` matches one of `globs` (see PackOptions::exclude_globs).
bool MatchesPackExclude(const std::string& rel_path, const std::vector<std::string>& globs);

struct PackResult {
    std::filesystem::path output;
    std::size_t entry_count = 0;
    std::uint64_t archive_size = 0;
    // Files left out by an exclude (default, cache or --exclude).
    std::vector<std::string> excluded;
};

// Pack `in_dir` (recursively) into a self-contained executable at
// `out_path`.
//
// Steps:
//  1. Copies the running binary's host bytes to `out_path`. If the
//     running binary itself already has a trailing ZIP, only the
//     pre-bundle prefix is copied -- so re-pack is idempotent.
//  2. Walks `in_dir` recursively. Files matching the default secret
//     deny list (*.env, secrets/*, *.pem, *.key) cause a PackError
//     unless `options.allow_secrets` is true.
//  3. Writes an archive (via archive_io::WriteArchive) and appends it.
//  4. Copies executable bits from the running binary onto the output
//     (best-effort, Unix only).
//
// Throws PackError on any I/O or policy failure. Leaves `out_path` in
// an undefined state on throw -- callers are expected to delete it.
PackResult Pack(const std::filesystem::path& in_dir,
                const std::filesystem::path& out_path,
                const PackOptions& options = {});

// Print bundle info for a binary on disk. Returns 0 when a bundle is
// found and listed; 1 when no bundle is present.
int PrintBundleInfoForPath(const std::filesystem::path& binary, std::ostream& os);

// Print bundle info for the running binary (convenience).
int PrintBundleInfo(std::ostream& os);

struct UnpackResult {
    std::size_t entries_written = 0;
};

// Unpack the bundle from `binary` into `dst_dir`. Creates `dst_dir`
// (and intermediate dirs per entry) if missing. Throws PackError if
// the binary has no bundle or any entry can't be written.
UnpackResult UnpackBundleFromPath(const std::filesystem::path& binary,
                                  const std::filesystem::path& dst_dir);

// Unpack the running binary's bundle (convenience).
UnpackResult UnpackBundle(const std::filesystem::path& dst_dir);

// Whether `rel_path` matches the default secret exclude list. The
// patterns:
//   - `*.env`     at any depth                (e.g. `.env`, `cfg/.env`)
//   - `secrets/`  segment at any depth        (e.g. `secrets/x`, `a/secrets/x`)
//   - `*.pem`     at any depth
//   - `*.key`     at any depth
bool IsSecretExcluded(const std::string& rel_path);

}  // namespace flapi
