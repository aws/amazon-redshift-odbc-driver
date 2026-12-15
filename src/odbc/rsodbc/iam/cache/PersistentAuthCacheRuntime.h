/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _PERSISTENTAUTHCACHERUNTIME_H_
#define _PERSISTENTAUTHCACHERUNTIME_H_

#include "PersistentAuthCache.h"

#include <memory>
#include <string>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

/**
 * The one activation rule every direct browser plug-in shares: explicit
 * opt-in, no cache override, no authentication profile, and an exact
 * case-insensitive match against the expected plug-in name.
 */
bool PersistentDirectPluginCacheActivates(
    const char *in_expectedPluginName, const std::string &in_pluginName,
    const std::string &in_authProfile, bool in_enablePersistentCache,
    bool in_disableCache) noexcept;

/** Exact BrowserSAML activation rule for the direct plug-in path. */
bool PersistentBrowserSamlCacheActivates(
    const std::string &in_pluginName, const std::string &in_authProfile,
    bool in_enablePersistentCache, bool in_disableCache) noexcept;

/** Exact BrowserIdcAuthPlugin activation rule for the direct native path. */
bool PersistentBrowserIdcCacheActivates(
    const std::string &in_pluginName, const std::string &in_authProfile,
    bool in_enablePersistentCache, bool in_disableCache) noexcept;

/** Owns the four platform seams before the coordinator that borrows them. */
class PersistentAuthCacheRuntime final {
  public:
    /**
     * Creates a runtime from complete platform services, or null when any
     * service is absent or construction fails.
     */
    static std::unique_ptr<PersistentAuthCacheRuntime> Create(
        std::shared_ptr<ICacheStore> in_store,
        std::shared_ptr<ICacheLockProvider> in_locks,
        std::shared_ptr<IClock> in_clock,
        std::shared_ptr<ISecureRandom> in_random) noexcept;

    /** Returns the coordinator whose dependencies this runtime owns. */
    PersistentAuthCache &Cache() noexcept { return m_cache; }

  private:
    /** Constructs after Create has verified every shared dependency. */
    PersistentAuthCacheRuntime(std::shared_ptr<ICacheStore> in_store,
                               std::shared_ptr<ICacheLockProvider> in_locks,
                               std::shared_ptr<IClock> in_clock,
                               std::shared_ptr<ISecureRandom> in_random);

    /** Protected-store lifetime owner. */
    std::shared_ptr<ICacheStore> m_store;
    /** Cross-process lock-provider lifetime owner. */
    std::shared_ptr<ICacheLockProvider> m_locks;
    /** Clock lifetime owner. */
    std::shared_ptr<IClock> m_clock;
    /** Secure-random lifetime owner. */
    std::shared_ptr<ISecureRandom> m_random;
    /** Declared last so the borrowed dependencies outlive the coordinator. */
    PersistentAuthCache m_cache;
};

/** Windows runtime, or null on Linux/macOS and on platform setup failure. */
std::unique_ptr<PersistentAuthCacheRuntime>
CreatePlatformPersistentAuthCacheRuntime() noexcept;

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif
