#pragma once

#include "archive_io.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/file_open_flags.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace flapi {

class DatabaseManager;

constexpr const char* kEmbedScheme = "embed://";

// DuckDB FileSystem implementation that serves entries from an
// in-memory ZIP via the `embed://` scheme. Sibling to
// `EmbeddedArchiveFileProvider` (#43) -- the two share one
// `std::shared_ptr<const ArchiveEntries>` so there is exactly one
// decompressed copy in memory.
//
// The spike's hard-won lesson is encoded in this override set:
// `OpenFile` / `Read` / `Seek` / `GetFileSize` alone are not enough
// for `read_csv()`. We also override `Glob` (path expansion happens
// before opening) and `SeekPosition` (the base class throws
// "not implemented" rather than no-oping for either).
class EmbeddedFileSystem : public ::duckdb::FileSystem {
public:
    explicit EmbeddedFileSystem(std::shared_ptr<const ArchiveEntries> entries);
    ~EmbeddedFileSystem() override = default;

    ::duckdb::unique_ptr<::duckdb::FileHandle> OpenFile(
        const std::string& path,
        ::duckdb::FileOpenFlags flags,
        ::duckdb::optional_ptr<::duckdb::FileOpener> opener = nullptr) override;

    int64_t Read(::duckdb::FileHandle& handle, void* buffer, int64_t nr_bytes) override;
    void Read(::duckdb::FileHandle& handle, void* buffer, int64_t nr_bytes,
              ::duckdb::idx_t location) override;

    int64_t GetFileSize(::duckdb::FileHandle& handle) override;
    ::duckdb::timestamp_t GetLastModifiedTime(::duckdb::FileHandle& handle) override;

    void Seek(::duckdb::FileHandle& handle, ::duckdb::idx_t location) override;
    ::duckdb::idx_t SeekPosition(::duckdb::FileHandle& handle) override;

    ::duckdb::vector<::duckdb::OpenFileInfo> Glob(
        const std::string& path,
        ::duckdb::FileOpener* opener = nullptr) override;

    bool CanHandleFile(const std::string& fpath) override;
    bool FileExists(const std::string& filename,
                    ::duckdb::optional_ptr<::duckdb::FileOpener> opener = nullptr) override;
    bool OnDiskFile(::duckdb::FileHandle& handle) override;
    bool CanSeek() override { return true; }

    std::string GetName() const override { return "embed"; }

private:
    std::shared_ptr<const ArchiveEntries> _entries;
};

// `embed://<rel>` outside a packed binary: <root>/<rel> on the local disk, so
// a configuration written for `flapi pack` also runs from its source tree.
// Paths that escape `root` are refused, as they cannot exist in a bundle.
class DirectoryEmbedFileSystem : public ::duckdb::FileSystem {
public:
    explicit DirectoryEmbedFileSystem(std::filesystem::path root);
    ~DirectoryEmbedFileSystem() override = default;

    ::duckdb::unique_ptr<::duckdb::FileHandle> OpenFile(
        const std::string& path,
        ::duckdb::FileOpenFlags flags,
        ::duckdb::optional_ptr<::duckdb::FileOpener> opener = nullptr) override;
    ::duckdb::vector<::duckdb::OpenFileInfo> Glob(
        const std::string& path,
        ::duckdb::FileOpener* opener = nullptr) override;
    bool CanHandleFile(const std::string& fpath) override;
    bool FileExists(const std::string& filename,
                    ::duckdb::optional_ptr<::duckdb::FileOpener> opener = nullptr) override;
    std::string GetName() const override { return "embed-directory"; }

    /// The local path `embed://<rel>` names; throws for one outside root.
    std::string MapPath(const std::string& path) const;

private:
    std::filesystem::path _root;
    ::duckdb::unique_ptr<::duckdb::FileSystem> _local;
};

// Registers the embed:// filesystem on `db_manager`'s DuckDB instance: the
// bundle's EmbeddedFileSystem when one was set via FileProviderFactory, else
// (when `config_dir` is given) a DirectoryEmbedFileSystem over it. No-op when
// the DatabaseManager isn't initialised yet. Returns true if one was registered.
// Replaces an embed:// filesystem registered earlier on the same instance.
bool RegisterEmbeddedFileSystem(DatabaseManager& db_manager, const std::string& config_dir = "");

// Removes the embed:// filesystems flAPI registers, if present. A host's
// instance outlives flAPI (flapi::Embedder), and one flAPI registered must not
// stay behind on it.
void UnregisterEmbeddedFileSystems(::duckdb::FileSystem& fs);
void UnregisterEmbeddedFileSystems(::duckdb::DatabaseInstance& instance);

}  // namespace flapi
