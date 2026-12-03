#include "media_cache.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "base64.h"
#include "kakao_core.h"
#include "ui/application.h"

namespace fs = std::filesystem;

namespace cutefish_kakao {

namespace {

std::atomic<uint64_t> g_tmpSeq{1};

std::string resolveCacheDir()
{
    std::string base;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        base = xdg;
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        base = std::string(home) + "/.cache";
    } else {
        base = "/tmp";
    }
    return base + "/cutefish-kakao";
}

std::string sanitizeExt(const std::string& ext)
{
    std::string out;
    for (unsigned char c : ext) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
            if (out.size() >= 10) break;
        }
    }
    return out.empty() ? std::string("dat") : out;
}

std::string fnv1aHex128(const std::string& s)
{
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 1099511628211ULL ^ 0x9e3779b97f4a7c15ULL;
    for (unsigned char c : s) {
        h1 ^= c;
        h1 *= 1099511628211ULL;
        h2 ^= (static_cast<uint64_t>(c) + 0x55U);
        h2 *= 1099511628211ULL;
    }
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << h1 << std::setw(16) << h2;
    return oss.str();
}

bool isValidNonEmptyFile(const std::string& path)
{
    std::error_code ec;
    return !path.empty() && fs::is_regular_file(path, ec) && fs::file_size(path, ec) > 0;
}

} // namespace

MediaCache::MediaCache(cutefish::ui::Application& app)
    : m_app(app)
    , m_cacheDir(resolveCacheDir())
{
    std::error_code ec;
    fs::create_directories(m_cacheDir + "/media", ec);
    fs::create_directories(m_cacheDir + "/avatars", ec);
    fs::create_directories(m_cacheDir + "/tmp", ec);
    fs::permissions(m_cacheDir,
                    fs::perms::owner_all,
                    fs::perm_options::replace,
                    ec);
}

MediaCache::~MediaCache()
{
    m_jobs.clear();
}

std::optional<std::string> MediaCache::cachedPathIfExists(const std::string& url) const
{
    if (url.empty()) return std::nullopt;
    auto it = m_resolved.find(url);
    if (it != m_resolved.end() && isValidNonEmptyFile(it->second)) {
        return it->second;
    }
    return std::nullopt;
}

void MediaCache::pruneFinishedJobs()
{
    m_jobs.erase(
        std::remove_if(m_jobs.begin(), m_jobs.end(), [](const cutefish::base::Job& j) {
            return !j.isPending();
        }),
        m_jobs.end());
}

void MediaCache::dispatchWaiters(const std::string& url, const std::string& localPath)
{
    auto it = m_waiters.find(url);
    if (it == m_waiters.end()) return;
    auto callbacks = std::move(it->second);
    m_waiters.erase(it);
    for (auto& cb : callbacks) {
        if (cb) cb(localPath);
    }
}

void MediaCache::fetchUrl(const std::string& url,
                          const std::string& ext,
                          int64_t chatId,
                          int64_t logId,
                          bool allowDaemonFallback,
                          Callback callback)
{
    if (url.empty()) {
        if (callback) callback("");
        return;
    }

    if (auto cached = cachedPathIfExists(url)) {
        if (callback) {
            std::string path = *cached;
            m_app.loop().post([cb = std::move(callback), path]() {
                cb(path);
            });
        }
        return;
    }

    const bool firstWaiter = (m_waiters.find(url) == m_waiters.end());
    m_waiters[url].push_back(std::move(callback));
    if (!firstWaiter) {
        return;
    }

    pruneFinishedJobs();
    std::string cacheDirCopy = m_cacheDir;
    std::string cleanExt = sanitizeExt(ext);
    std::string urlCopy = url;

    auto job = cutefish::base::ThreadPool::global().run(
        [urlCopy, cacheDirCopy, cleanExt]() -> std::pair<std::string, int> {
            int httpStatus = 0;
            char* raw = kakao_core_download_public_media(
                urlCopy.c_str(),
                cacheDirCopy.c_str(),
                cleanExt.c_str(),
                &httpStatus);
            std::string outPath;
            if (raw) {
                outPath = raw;
                kakao_core_free_string(raw);
            }
            return {outPath, httpStatus};
        },
        [this, urlCopy, cleanExt, chatId, logId, allowDaemonFallback](std::pair<std::string, int> res) {
            pruneFinishedJobs();
            const std::string& localPath = res.first;
            if (isValidNonEmptyFile(localPath)) {
                m_resolved[urlCopy] = localPath;
                dispatchWaiters(urlCopy, localPath);
                return;
            }
            if (allowDaemonFallback && onRequestDaemonMedia) {
                if (m_daemonRequested.insert(urlCopy).second) {
                    onRequestDaemonMedia(chatId, logId, urlCopy, cleanExt);
                }
                return;
            }
            dispatchWaiters(urlCopy, "");
        });
    m_jobs.push_back(std::move(job));
}

void MediaCache::handleDaemonMediaData(const std::string& url,
                                       const std::string& ext,
                                       const std::string& dataBase64)
{
    m_daemonRequested.erase(url);
    std::string bytes;
    if (dataBase64.empty() || !base64Decode(dataBase64, bytes) || bytes.empty()) {
        dispatchWaiters(url, "");
        return;
    }

    const std::string cleanExt = sanitizeExt(ext);
    const std::string target = m_cacheDir + "/media/daemon_" + fnv1aHex128(url) + "." + cleanExt;
    const uint64_t seq = g_tmpSeq.fetch_add(1, std::memory_order_relaxed);
    const std::string tmp = target + ".part." + std::to_string(seq);

    std::error_code ec;
    fs::create_directories(m_cacheDir + "/media", ec);

    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            dispatchWaiters(url, "");
            return;
        }
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) {
            fs::remove(tmp, ec);
            dispatchWaiters(url, "");
            return;
        }
    }

    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(tmp, ec);
        dispatchWaiters(url, "");
        return;
    }

    m_resolved[url] = target;
    dispatchWaiters(url, target);
}

std::string MediaCache::saveLocalCopyForSentFile(const std::string& srcPath) const
{
    if (!isValidNonEmptyFile(srcPath)) return {};
    if (srcPath.rfind("/tmp/", 0) != 0) {
        return srcPath;
    }
    std::error_code ec;
    fs::path p(srcPath);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    uint64_t seq = g_tmpSeq.fetch_add(1, std::memory_order_relaxed);
    std::string fname = p.filename().string();
    std::string dst = m_cacheDir + "/media/sent_" + std::to_string(ms) + "_" + std::to_string(seq) + "_" + fname;
    if (saveFileAs(srcPath, dst)) {
        return dst;
    }
    return srcPath;
}

std::string MediaCache::createTempFile(const std::string& prefix,
                                       const std::string& ext,
                                       const std::string& bytes) const
{
    if (bytes.empty()) return {};
    std::error_code ec;
    fs::create_directories(m_cacheDir + "/tmp", ec);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    uint64_t seq = g_tmpSeq.fetch_add(1, std::memory_order_relaxed);
    std::string path = m_cacheDir + "/tmp/" + prefix + "_" + std::to_string(ms) + "_"
        + std::to_string(seq) + "." + sanitizeExt(ext);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return {};
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return out ? path : std::string{};
}

bool MediaCache::saveFileAs(const std::string& srcPath, const std::string& destPath)
{
    if (!isValidNonEmptyFile(srcPath) || destPath.empty()) return false;
    std::ifstream in(srcPath, std::ios::binary);
    if (!in) return false;
    std::ofstream out(destPath, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << in.rdbuf();
    out.flush();
    return static_cast<bool>(out);
}

} // namespace cutefish_kakao
