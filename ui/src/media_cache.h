#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/thread_pool.h"

namespace cutefish::ui {
class Application;
}

namespace cutefish_kakao {

class MediaCache
{
public:
    using Callback = std::function<void(const std::string& localPath)>;

    explicit MediaCache(cutefish::ui::Application& app);
    ~MediaCache();

    const std::string& cacheDir() const { return m_cacheDir; }

    std::optional<std::string> cachedPathIfExists(const std::string& url) const;

    void fetchUrl(const std::string& url,
                  const std::string& ext,
                  int64_t chatId,
                  int64_t logId,
                  bool allowDaemonFallback,
                  Callback callback);

    void handleDaemonMediaData(const std::string& url,
                               const std::string& ext,
                               const std::string& dataBase64);

    std::string saveLocalCopyForSentFile(const std::string& srcPath) const;
    std::string createTempFile(const std::string& prefix,
                               const std::string& ext,
                               const std::string& bytes) const;
    static bool saveFileAs(const std::string& srcPath, const std::string& destPath);

    std::function<void(int64_t chatId, int64_t logId, const std::string& url, const std::string& ext)>
        onRequestDaemonMedia;

private:
    void pruneFinishedJobs();
    void dispatchWaiters(const std::string& url, const std::string& localPath);

    cutefish::ui::Application& m_app;
    std::string m_cacheDir;
    std::unordered_map<std::string, std::string> m_resolved;
    std::unordered_map<std::string, std::vector<Callback>> m_waiters;
    std::unordered_set<std::string> m_daemonRequested;
    std::vector<cutefish::base::Job> m_jobs;
};

} // namespace cutefish_kakao
