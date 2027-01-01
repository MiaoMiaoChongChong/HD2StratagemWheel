#pragma once

#include "stratagem_db.hpp"
#include "version.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace hd2 {

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
    bool prerelease = false;
    bool valid = false;

    std::string ToString() const;
};

struct ReleaseInfo {
    std::string tag_name;      // e.g. "v1.3.3"
    std::string version;       // normalized "1.3.3"
    std::string title;         // release name/headline
    std::string body;          // release notes markdown/text
    std::string html_url;      // https://github.com/<owner>/<repo>/releases/tag/<tag>
    std::string published_at;  // ISO-8601 UTC timestamp
    std::string asset_name;    // e.g. "HD2StratagemWheel-v1.3.3-win64.zip"
    std::string download_url;  // HTTPS asset download URL
    std::string sha256;        // optional 64-char lowercase hex digest
    uint64_t asset_size = 0;
};

struct UpdateCheckResult {
    bool ok = false;
    bool cancelled = false;
    bool update_available = false;
    bool used_redirect_fallback = false;
    std::string current_version;
    ReleaseInfo release;
    std::string error;
};

enum class UpdateStagePhase : int {
    Idle = 0,
    Downloading = 1,
    Verifying = 2,
    Extracting = 3,
    Preparing = 4,
};

struct UpdateStageResult {
    bool ok = false;
    bool cancelled = false;
    std::filesystem::path staging_dir;
    std::filesystem::path payload_dir;
    std::filesystem::path script_path;
    std::filesystem::path plan_path;
    std::string verified_sha256;
    std::string new_version;
    std::string error;
};

struct LaunchUpdaterResult {
    bool ok = false;
    bool used_elevation = false;
    bool user_cancelled_uac = false;
    std::string error;
};

using UpdateProgressCallback = std::function<void(UpdateStagePhase phase, uint64_t downloaded, uint64_t total)>;

// Pure version & release parsing helpers (unit-tested offline).
SemVer ParseSemVer(std::string_view raw);
int CompareSemVer(const SemVer& a, const SemVer& b);
bool IsNewerVersion(std::string_view current_ver, std::string_view remote_tag);
bool IsTrustedGitHubUrl(std::string_view url);
std::string ExtractSha256FromReleaseBody(std::string_view body);
std::string ParseSha256SidecarText(std::string_view text, std::string_view expected_asset_name = {});
bool ParseGitHubReleaseJson(const std::string& raw_json, ReleaseInfo& out, std::string& err_out);

// Integrity, archive extraction & staging helpers.
bool ComputeFileSha256Hex(const std::filesystem::path& path, std::string& hex_out, std::string& err_out);
bool ExtractZipSafely(const std::filesystem::path& zip_path,
                      const std::filesystem::path& dest_dir,
                      const std::atomic<bool>* cancel_flag,
                      std::string& err_out);
bool LocateExtractedPayloadRoot(const std::filesystem::path& extract_dir,
                                std::filesystem::path& payload_root_out,
                                std::string& err_out);
bool IsDirectoryWritable(const std::filesystem::path& dir);
bool WriteApplyUpdateArtifacts(const std::filesystem::path& staging_dir,
                               const std::filesystem::path& payload_dir,
                               const std::filesystem::path& target_dir,
                               const std::filesystem::path& exe_path,
                               DWORD old_pid,
                               const std::string& new_version,
                               bool relaunch,
                               std::filesystem::path& script_path_out,
                               std::filesystem::path& plan_path_out,
                               std::string& err_out);

// Network & end-to-end updater operations.
UpdateCheckResult CheckForUpdates(const std::string& current_version,
                                  const std::atomic<bool>* cancel_flag = nullptr,
                                  const std::string& owner = HD2_GITHUB_OWNER,
                                  const std::string& repo = HD2_GITHUB_REPO);

UpdateStageResult DownloadAndStageUpdate(const ReleaseInfo& release,
                                         const std::filesystem::path& target_dir,
                                         const std::filesystem::path& exe_path,
                                         const StratagemDatabase* current_db,
                                         const std::atomic<bool>* cancel_flag,
                                         const UpdateProgressCallback& on_progress);

LaunchUpdaterResult LaunchStagedUpdater(const UpdateStageResult& staged,
                                        const std::filesystem::path& target_dir,
                                        HWND parent_hwnd);

void CleanupStaleUpdateStagingDirs();

}  // namespace hd2
