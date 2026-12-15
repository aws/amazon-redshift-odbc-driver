/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include "PersistentAuthCacheRuntime.h"

#include "AuthCacheAscii.h"

#include "../rs_iam_support.h"

#ifdef _WIN32
#include "WindowsPersistentAuthCache.h"
#endif

#include <chrono>
#include <utility>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {
namespace {

bool EqualsIgnoreCase(const std::string &in_lhs,
                      const char *in_rhs) noexcept {
    const std::size_t length = std::char_traits<char>::length(in_rhs);
    if (in_lhs.size() != length) {
        return false;
    }
    for (std::size_t i = 0; i < length; ++i) {
        if (AsciiCase::LowercaseCharacter(
                static_cast<unsigned char>(in_lhs[i])) !=
            AsciiCase::LowercaseCharacter(
                static_cast<unsigned char>(in_rhs[i]))) {
            return false;
        }
    }
    return true;
}

/** Production wall and monotonic clock implementation. */
class SystemCacheClock final : public IClock {
  public:
    /** Returns the system clock as Unix epoch milliseconds. */
    int64_t UtcMillis() const noexcept override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    /** Returns the process monotonic clock for lock deadlines. */
    SteadyTime SteadyNow() const noexcept override {
        return std::chrono::steady_clock::now();
    }
};

} // namespace

bool PersistentDirectPluginCacheActivates(
    const char *in_expectedPluginName, const std::string &in_pluginName,
    const std::string &in_authProfile, bool in_enablePersistentCache,
    bool in_disableCache) noexcept {
    return in_enablePersistentCache && !in_disableCache &&
           in_authProfile.empty() &&
           EqualsIgnoreCase(in_pluginName, in_expectedPluginName);
}

bool PersistentBrowserSamlCacheActivates(
    const std::string &in_pluginName, const std::string &in_authProfile,
    bool in_enablePersistentCache, bool in_disableCache) noexcept {
    return PersistentDirectPluginCacheActivates(
        IAM_PLUGIN_BROWSER_SAML, in_pluginName, in_authProfile,
        in_enablePersistentCache, in_disableCache);
}

bool PersistentBrowserIdcCacheActivates(
    const std::string &in_pluginName, const std::string &in_authProfile,
    bool in_enablePersistentCache, bool in_disableCache) noexcept {
    return PersistentDirectPluginCacheActivates(
        PLUGIN_BROWSER_IDC_AUTH, in_pluginName, in_authProfile,
        in_enablePersistentCache, in_disableCache);
}

PersistentAuthCacheRuntime::PersistentAuthCacheRuntime(
    std::shared_ptr<ICacheStore> in_store,
    std::shared_ptr<ICacheLockProvider> in_locks,
    std::shared_ptr<IClock> in_clock,
    std::shared_ptr<ISecureRandom> in_random)
    : m_store(std::move(in_store)), m_locks(std::move(in_locks)),
      m_clock(std::move(in_clock)), m_random(std::move(in_random)),
      m_cache(*m_store, *m_locks, *m_clock, *m_random) {}

std::unique_ptr<PersistentAuthCacheRuntime>
PersistentAuthCacheRuntime::Create(
    std::shared_ptr<ICacheStore> in_store,
    std::shared_ptr<ICacheLockProvider> in_locks,
    std::shared_ptr<IClock> in_clock,
    std::shared_ptr<ISecureRandom> in_random) noexcept {
    if (!in_store || !in_locks || !in_clock || !in_random) {
        return nullptr;
    }

    // Construct only after all borrowed coordinator dependencies are present.
    try {
        return std::unique_ptr<PersistentAuthCacheRuntime>(
            new PersistentAuthCacheRuntime(
                std::move(in_store), std::move(in_locks),
                std::move(in_clock), std::move(in_random)));
    } catch (...) {
        return nullptr;
    }
}

std::unique_ptr<PersistentAuthCacheRuntime>
CreatePlatformPersistentAuthCacheRuntime() noexcept {
#ifdef _WIN32
    // Windows supplies user-bound storage, locking, clock, and random services.
    try {
        return PersistentAuthCacheRuntime::Create(
            std::make_shared<WindowsCredentialStore>(),
            std::make_shared<WindowsCacheLockProvider>(),
            std::make_shared<SystemCacheClock>(),
            std::make_shared<WindowsSecureRandom>());
    } catch (...) {
        return nullptr;
    }
#else
    return nullptr;
#endif
}

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift
