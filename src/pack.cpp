#include "pack.hpp"

#include "bundle_locator.hpp"
#include "macho_bundle.hpp"
#include "selfpath.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <ostream>
#include <regex>
#include <vector>

namespace flapi {

namespace {

// Case-INSENSITIVE: `.ENV`, `SECRETS/token` and `server.PEM` are the same files on a
// case-insensitive filesystem (macOS, Windows) and were bundled by the case-sensitive
// patterns. `.env.local` / `.env.production` style variants are covered too.
const std::array<std::regex, 5>& SecretPatterns() {
    static const std::array<std::regex, 5> patterns{
        std::regex(R"((^|/)[^/]*\.env$)", std::regex::icase),
        std::regex(R"((^|/)\.env\.[^/]*$)", std::regex::icase),
        std::regex(R"((^|/)secrets/)", std::regex::icase),
        std::regex(R"((^|/)[^/]*\.pem$)", std::regex::icase),
        std::regex(R"((^|/)[^/]*\.key$)", std::regex::icase),
    };
    return patterns;
}

std::int64_t ResolveSourceDateEpoch(const std::optional<std::int64_t>& explicit_val) {
    if (explicit_val.has_value()) {
        return *explicit_val;
    }
    if (const char* env = std::getenv("SOURCE_DATE_EPOCH")) {
        try {
            return static_cast<std::int64_t>(std::stoll(env));
        } catch (...) {
            // fall through to default
        }
    }
    return 0;
}

std::uint64_t HostByteCount(const std::filesystem::path& self_path) {
    auto file_size = std::filesystem::file_size(self_path);
    if (auto loc = LocateBundle(self_path); loc.has_value()) {
        return loc->offset;
    }
    return static_cast<std::uint64_t>(file_size);
}

void CopyHostPrefix(const std::filesystem::path& src,
                    const std::filesystem::path& dst,
                    std::uint64_t bytes_to_copy) {
    std::ifstream in(src, std::ios::binary);
    if (!in) {
        throw PackError("cannot open self-binary: " + src.string());
    }

    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw PackError("cannot create output binary: " + dst.string());
    }

    constexpr std::size_t kChunk = 64 * 1024;
    std::vector<char> buf(kChunk);
    std::uint64_t remaining = bytes_to_copy;
    while (remaining > 0) {
        const auto to_read = static_cast<std::streamsize>(
            std::min<std::uint64_t>(remaining, kChunk));
        in.read(buf.data(), to_read);
        const auto n = in.gcount();
        if (n <= 0) {
            throw PackError("short read from self-binary: " + src.string());
        }
        out.write(buf.data(), n);
        remaining -= static_cast<std::uint64_t>(n);
    }
}

void AppendArchive(const std::filesystem::path& path,
                   const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) {
        throw PackError("cannot append archive to " + path.string());
    }
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

std::regex PackGlobToRegex(const std::string& glob) {
    std::string out;
    for (std::size_t i = 0; i < glob.size(); ++i) {
        const char c = glob[i];
        if (c == '*') {
            if (i + 1 < glob.size() && glob[i + 1] == '*') {
                out += ".*";
                ++i;
            } else {
                out += "[^/]*";
            }
        } else if (c == '?') {
            out += "[^/]";
        } else if (std::string(".+^$()[]{}|\\").find(c) != std::string::npos) {
            out += '\\';
            out += c;
        } else {
            out += c;
        }
    }
    return std::regex(out);
}

ArchiveEntries CollectEntries(const std::filesystem::path& in_dir, bool allow_secrets,
                              const std::vector<std::string>& excludes, std::vector<std::string>& excluded) {
    if (!std::filesystem::exists(in_dir)) {
        throw PackError("input directory does not exist: " + in_dir.string());
    }
    if (!std::filesystem::is_directory(in_dir)) {
        throw PackError("input is not a directory: " + in_dir.string());
    }

    ArchiveEntries entries;
    for (const auto& dir_entry :
         std::filesystem::recursive_directory_iterator(in_dir)) {
        const auto rel = std::filesystem::relative(dir_entry.path(), in_dir);
        const std::string rel_str = rel.generic_string();  // always forward slashes

        // Never follow a link: one pointing outside the input tree would put that
        // file's contents (or a `../` entry name) into a distributable binary.
        if (dir_entry.is_symlink()) {
            throw PackError("refusing to bundle symlink: " + rel_str +
                            " (symlinks are not followed; copy the file into the tree instead)");
        }
        if (!dir_entry.is_regular_file()) {
            continue;
        }

        // Before the secret check: an excluded file is not bundled, so it cannot
        // leak, and a catalog that happens to sit under secrets/ must not block.
        if (MatchesPackExclude(rel_str, excludes)) {
            excluded.push_back(rel_str);
            continue;
        }

        if (rel_str.rfind(".flapi/", 0) == 0) {
            throw PackError("refusing to bundle " + rel_str +
                            ": .flapi/ is reserved for files flapi pack adds itself");
        }

        if (!allow_secrets && IsSecretExcluded(rel_str)) {
            throw PackError(
                "refusing to bundle secret-looking file: " + rel_str +
                " (override with --allow-secrets)");
        }

        std::ifstream f(dir_entry.path(), std::ios::binary);
        if (!f) {
            throw PackError("cannot read input file: " + dir_entry.path().string());
        }
        std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(f)),
                                       std::istreambuf_iterator<char>());
        entries.emplace(rel_str, std::move(data));
    }
    return entries;
}

// Embeds a filled DuckDB extension directory under kBundledExtensionsPrefix, keeping its
// <version>/<platform>/ layout so it can be extracted back into an extension directory.
void AddExtensionEntries(const std::filesystem::path& extensions_dir, ArchiveEntries& entries) {
    if (!std::filesystem::is_directory(extensions_dir)) {
        throw PackError("extension directory does not exist: " + extensions_dir.string());
    }
    for (const auto& dir_entry : std::filesystem::recursive_directory_iterator(extensions_dir)) {
        const auto rel = std::filesystem::relative(dir_entry.path(), extensions_dir).generic_string();
        if (dir_entry.is_symlink()) {
            throw PackError("refusing to bundle symlink in extension directory: " + rel);
        }
        if (!dir_entry.is_regular_file()) {
            continue;
        }
        std::ifstream f(dir_entry.path(), std::ios::binary);
        if (!f) {
            throw PackError("cannot read extension file: " + dir_entry.path().string());
        }
        entries.emplace(std::string(kBundledExtensionsPrefix) + rel,
                        std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)),
                                                  std::istreambuf_iterator<char>()));
    }
}

void AddPrefixedEntries(const std::filesystem::path& src_dir,
                        const std::string& prefix,
                        bool allow_secrets,
                        ArchiveEntries& entries) {
    if (!std::filesystem::is_directory(src_dir)) {
        throw PackError("directory does not exist: " + src_dir.string());
    }
    for (const auto& dir_entry : std::filesystem::recursive_directory_iterator(src_dir)) {
        const auto rel = std::filesystem::relative(dir_entry.path(), src_dir).generic_string();
        if (dir_entry.is_symlink()) {
            throw PackError("refusing to bundle symlink: " + prefix + rel);
        }
        if (!dir_entry.is_regular_file()) {
            continue;
        }
        const std::string key = prefix + rel;
        if (!allow_secrets && IsSecretExcluded(key)) {
            throw PackError("refusing to bundle secret-looking file: " + key);
        }
        std::ifstream f(dir_entry.path(), std::ios::binary);
        if (!f) {
            throw PackError("cannot read file: " + dir_entry.path().string());
        }
        entries.emplace(key,
                        std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)),
                                                  std::istreambuf_iterator<char>()));
    }
}

void CopyExecutableBits(const std::filesystem::path& src,
                        const std::filesystem::path& dst) {
    std::error_code ec;
    const auto perms = std::filesystem::status(src, ec).permissions();
    if (ec) {
        return;
    }
    std::filesystem::permissions(dst, perms, ec);
    // best-effort -- ignore errors (filesystem may not support perms)
}

}  // namespace

bool MatchesPackExclude(const std::string& rel_path, const std::vector<std::string>& globs) {
    for (std::string glob : globs) {
        while (glob.size() > 1 && glob.back() == '/') {
            glob.pop_back();
        }
        if (glob.rfind("./", 0) == 0) {
            glob = glob.substr(2);
        }
        if (glob.empty()) {
            continue;
        }
        const std::regex re = PackGlobToRegex(glob);
        const bool anywhere = glob.find('/') == std::string::npos;
        // The path itself and every directory above it: excluding `cache_data`
        // excludes cache_data/a/b.parquet.
        std::string::size_type end = 0;
        while (true) {
            end = rel_path.find('/', end);
            const std::string prefix = end == std::string::npos ? rel_path : rel_path.substr(0, end);
            if (std::regex_match(prefix, re)) {
                return true;
            }
            if (anywhere) {
                const auto slash = prefix.rfind('/');
                const std::string name = slash == std::string::npos ? prefix : prefix.substr(slash + 1);
                if (std::regex_match(name, re)) {
                    return true;
                }
            }
            if (end == std::string::npos) {
                break;
            }
            ++end;
        }
    }
    return false;
}

bool IsSecretExcluded(const std::string& rel_path) {
    for (const auto& re : SecretPatterns()) {
        if (std::regex_search(rel_path, re)) {
            return true;
        }
    }
    return false;
}

PackResult Pack(const std::filesystem::path& in_dir,
                const std::filesystem::path& out_path,
                const PackOptions& options) {
    // Collect (and validate against the secret deny list) BEFORE doing any
    // I/O on the output. Otherwise a rejected `.env` leaves a multi-GB
    // half-written binary sitting in the user's tmp dir.
    std::vector<std::string> excludes = DefaultPackExcludes();
    excludes.insert(excludes.end(), options.exclude_globs.begin(), options.exclude_globs.end());
    std::vector<std::string> excluded;
    auto entries = CollectEntries(in_dir, options.allow_secrets, excludes, excluded);
    if (options.extensions_dir) {
        AddExtensionEntries(*options.extensions_dir, entries);
    }
    if (options.extra_ui_assets_dir) {
        AddPrefixedEntries(*options.extra_ui_assets_dir, "ui-assets/", options.allow_secrets, entries);
    }

    ArchiveWriteOptions write_opts;
    write_opts.source_date_epoch = ResolveSourceDateEpoch(options.source_date_epoch);
    const auto archive = WriteArchive(entries, write_opts);

    const auto host_path = options.host_binary_override.value_or(GetSelfPath());

    PackResult r;
    r.output = out_path;
    r.entry_count = entries.size();
    r.archive_size = archive.size();
    r.excluded = std::move(excluded);

    // Try the reserved-segment path on macOS (kReservedSegment mode).
    // The Mach-O parser lives on every platform, so we can probe for
    // the section anywhere -- but in practice only macOS builds emit
    // one. If the host has no section, fall through to the append path.
    bool used_section_path = false;
    if (options.macos_mode == MacOSPackMode::kReservedSegment) {
        if (auto sect = LocateFlapiSection(host_path); sect.has_value()) {
            // Copy the entire host (including the placeholder section),
            // then overwrite the section bytes in place.
            std::error_code ec;
            std::filesystem::copy_file(
                host_path, out_path,
                std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                throw PackError("cannot copy host binary to " + out_path.string());
            }
            CopyExecutableBits(host_path, out_path);
            OverwriteFlapiSection(out_path, *sect, archive);
            used_section_path = true;
        }
    }

    if (!used_section_path) {
        const auto host_bytes = HostByteCount(host_path);
        CopyHostPrefix(host_path, out_path, host_bytes);
        CopyExecutableBits(host_path, out_path);
        AppendArchive(out_path, archive);
    }

    // Re-sign on Darwin. CodesignBinary is a benign no-op on other
    // platforms so we don't need a platform guard here.
    //
    // Note on the --macos-append legacy path: codesign --force fails
    // with "main executable failed strict validation" because the
    // trailing ZIP after __LINKEDIT puts the binary outside what
    // codesign considers signable. That's the documented trade-off --
    // append-mode output is explicitly not notarisable. We warn and
    // continue; only the reserved-segment path treats codesign failure
    // as fatal.
    if (options.codesign) {
        auto cs = CodesignBinary(out_path);
        if (cs.exit_code != 0) {
#ifdef __APPLE__
            if (used_section_path) {
                throw PackError("codesign failed (exit " +
                                 std::to_string(cs.exit_code) + "): " +
                                 cs.stderr_tail);
            }
            std::cerr << "flapi pack: warning: codesign failed on --macos-append "
                         "output (expected; result is not notarisable): "
                      << cs.stderr_tail << '\n';
#else
            (void)cs;  // unreachable in practice (we always set exit_code = 0)
#endif
        }
    }

    return r;
}

namespace {

std::vector<std::uint8_t> ReadBundleBytes(const std::filesystem::path& binary,
                                          const BundleLocation& loc) {
    std::ifstream f(binary, std::ios::binary);
    if (!f) {
        throw PackError("cannot open " + binary.string());
    }
    f.seekg(static_cast<std::streamoff>(loc.offset), std::ios::beg);

    std::vector<std::uint8_t> bytes(loc.size);
    f.read(reinterpret_cast<char*>(bytes.data()),
           static_cast<std::streamsize>(loc.size));
    if (static_cast<std::uint64_t>(f.gcount()) != loc.size) {
        throw PackError("short bundle read from " + binary.string());
    }
    return bytes;
}

}  // namespace

int PrintBundleInfoForPath(const std::filesystem::path& binary, std::ostream& os) {
    os << "Binary: " << binary.string() << "\n";

    auto loc = LocateBundle(binary);
    if (!loc.has_value()) {
        os << "Bundle: none (filesystem mode)\n";
        return 1;
    }

    os << "Bundle offset: " << loc->offset << "\n";
    os << "Bundle size:   " << loc->size << " bytes\n";

    auto bytes = ReadBundleBytes(binary, *loc);
    auto entries = ReadArchive(bytes);

    os << "Entries (" << entries.size() << "):\n";
    for (const auto& [name, data] : entries) {
        os << "  " << name << " (" << data.size() << " bytes)\n";
    }
    return 0;
}

int PrintBundleInfo(std::ostream& os) {
    return PrintBundleInfoForPath(GetSelfPath(), os);
}

UnpackResult UnpackBundleFromPath(const std::filesystem::path& binary,
                                  const std::filesystem::path& dst_dir) {
    auto loc = LocateBundle(binary);
    if (!loc.has_value()) {
        throw PackError("no bundle present in " + binary.string());
    }

    auto bytes = ReadBundleBytes(binary, *loc);
    auto entries = ReadArchive(bytes);

    std::error_code ec;
    std::filesystem::create_directories(dst_dir, ec);
    if (ec) {
        throw PackError("cannot create unpack directory: " + dst_dir.string());
    }

    const auto dst_root = std::filesystem::weakly_canonical(dst_dir, ec);
    UnpackResult r;
    for (const auto& [name, data] : entries) {
        // ReadArchive already refuses unsafe names; re-checked here because this is the
        // function that writes, and the destination may contain symlinks of its own.
        if (!IsSafeArchiveEntryName(name)) {
            throw PackError("unsafe entry name in bundle (outside --to): '" + name + "'");
        }
        auto out_path = dst_dir / name;
        std::filesystem::create_directories(out_path.parent_path(), ec);
        const auto parent_real = std::filesystem::weakly_canonical(out_path.parent_path(), ec);
        const auto rel_to_root = parent_real.lexically_relative(dst_root);
        if (ec || (!rel_to_root.empty() && *rel_to_root.begin() == "..") ||
            std::filesystem::is_symlink(out_path, ec)) {
            throw PackError("refusing to write '" + name + "': it resolves outside --to (symlink in the destination)");
        }

        std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            throw PackError("cannot write unpacked file: " + out_path.string());
        }
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
        ++r.entries_written;
    }
    return r;
}

UnpackResult UnpackBundle(const std::filesystem::path& dst_dir) {
    return UnpackBundleFromPath(GetSelfPath(), dst_dir);
}

}  // namespace flapi
