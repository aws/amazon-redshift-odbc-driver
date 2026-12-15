/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include "BrowserSamlCacheTestProbe.h"

#include "BrowserIdcAuthPlugin.h"
#include "BrowserIdcCacheContext.h"

#include "IAMBrowserSamlCredentialsProvider.h"
#include "IAMUtils.h"
#include "BrowserSamlCacheContext.h"
#include "PersistentAuthCacheCodec.h"
#include "PersistentAuthCacheRuntime.h"
#include "RsCredentials.h"
#include "RsErrorException.h"
#include "RsIamClient.h"
#include "RsIamHelper.h"
#include "RsSettings.h"

#include <aws/core/utils/Array.h>
#include <aws/core/utils/DateTime.h>
#include <aws/core/utils/base64/Base64.h>
#include <aws/sts/model/Credentials.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Redshift {
namespace IamSupport {
namespace {

using namespace AuthCache;

class ProbeFailure final : public std::runtime_error {
  public:
    explicit ProbeFailure(const std::string &in_message)
        : std::runtime_error(in_message) {}
};

void Require(bool in_condition, const char *in_message) {
    if (!in_condition) {
        throw ProbeFailure(in_message);
    }
}

class MemoryStore final : public ICacheStore {
  public:
    StoreRead Read(const EntryName &in_name,
                   std::size_t in_maxBytes) noexcept override {
        try {
            StoreRead result;
            if (unavailableReads) {
                return result;
            }
            const auto found = values.find(EntryNameSuffix(in_name));
            if (found == values.end()) {
                result.status = ReadStatus::Absent;
                return result;
            }
            if (found->second.size() > in_maxBytes) {
                result.status = ReadStatus::Oversized;
                return result;
            }
            result.bytes =
                SecretBytes(found->second.data(), found->second.size());
            result.status = ReadStatus::Found;
            return result;
        } catch (...) {
            return StoreRead();
        }
    }

    MutationStatus Replace(const EntryName &in_name, const uint8_t *in_data,
                           std::size_t in_size) noexcept override {
        try {
            if ((in_name.isSalt && failSaltReplace) ||
                (!in_name.isSalt && failEntryReplace) || in_data == nullptr ||
                in_size == 0) {
                return MutationStatus::Failed;
            }
            values[EntryNameSuffix(in_name)] =
                std::vector<uint8_t>(in_data, in_data + in_size);
            return MutationStatus::Changed;
        } catch (...) {
            return MutationStatus::Failed;
        }
    }

    MutationStatus Delete(const EntryName &in_name) noexcept override {
        return values.erase(EntryNameSuffix(in_name)) != 0
                   ? MutationStatus::Changed
                   : MutationStatus::Absent;
    }

    const std::vector<uint8_t> *OneRecord() const {
        for (const auto &item : values) {
            if (item.first.compare(0, 6, "entry.") == 0) {
                return &item.second;
            }
        }
        return nullptr;
    }

    std::size_t RecordCount() const {
        return static_cast<std::size_t>(std::count_if(
            values.begin(), values.end(), [](const auto &item) {
                return item.first.compare(0, 6, "entry.") == 0;
            }));
    }

    std::map<std::string, std::vector<uint8_t>> values;
    bool unavailableReads = false;
    bool failSaltReplace = false;
    bool failEntryReplace = false;
};

class HeldLock final : public ICacheLock {};

class LockProvider final : public ICacheLockProvider {
  public:
    LockStatus Acquire(const EntryName &, SteadyTime,
                       std::unique_ptr<ICacheLock> &out_lock) noexcept override {
        if (unavailable) {
            out_lock.reset();
            return LockStatus::Unavailable;
        }
        try {
            out_lock.reset(new HeldLock());
            return LockStatus::Acquired;
        } catch (...) {
            return LockStatus::Unavailable;
        }
    }
    bool unavailable = false;
};

class ProbeClock final : public IClock {
  public:
    int64_t UtcMillis() const noexcept override { return utcMillis; }
    SteadyTime SteadyNow() const noexcept override { return steady; }

    int64_t utcMillis = 1700000000000LL;
    SteadyTime steady = SteadyTime(std::chrono::seconds(100));
};

class ProbeRandom final : public ISecureRandom {
  public:
    bool Fill(uint8_t *out_data, std::size_t in_size) noexcept override {
        if (fail || (in_size > 0 && out_data == nullptr)) {
            return false;
        }
        for (std::size_t i = 0; i < in_size; ++i) {
            out_data[i] = next++;
        }
        return true;
    }
    uint8_t next = 1;
    bool fail = false;
};

struct ProbeEnvironment final {
    std::shared_ptr<MemoryStore> store = std::make_shared<MemoryStore>();
    std::shared_ptr<LockProvider> locks = std::make_shared<LockProvider>();
    std::shared_ptr<ProbeClock> clock = std::make_shared<ProbeClock>();
    std::shared_ptr<ProbeRandom> random = std::make_shared<ProbeRandom>();

    std::unique_ptr<PersistentAuthCacheRuntime> Runtime() const {
        return PersistentAuthCacheRuntime::Create(store, locks, clock, random);
    }
};

IAMConfiguration BaseConfig() {
    IAMConfiguration config;
    config.SetPluginName("BrowserSAML");
    config.SetEnablePersistentCache(true);
    config.SetDisableCache(false);
    config.SetLoginURL("HTTPS://Login.Example.COM:443/saml?tenant=One");
    config.SetHost("Cluster.Account.US-WEST-2.Redshift.AmazonAWS.com");
    config.SetRegion("US-WEST-2");
    config.SetDatabase("dev");
    config.SetClusterId("cluster-one");
    config.SetDbUser("SamlUser");
    config.SetDbGroups("  Alpha,,Beta,\tGamma ");
    config.SetForceLowercase(true);
    config.SetAutoCreate(true);
    config.SetDbGroupsFilter("^skip$");
    config.SetPreferredRole("arn:aws:iam::123456789012:role/Preferred");
    config.SetDuration(3600);
    config.SetIdpResponseTimeout(120);
    return config;
}

class ProbeProvider final : public IAMBrowserSamlCredentialsProvider {
  public:
    ProbeProvider(const IAMConfiguration &in_config, int64_t in_expiration,
                  rs_string in_accessKey = "AKIA-PROBE")
        : IAMBrowserSamlCredentialsProvider(in_config),
          expiration(in_expiration), accessKey(std::move(in_accessKey)) {}

    void SetRuntimeForTest(
        std::unique_ptr<PersistentAuthCacheRuntime> in_runtime) {
        SetPersistentCacheRuntime(std::move(in_runtime));
    }

    bool BuildRequestForTest(CacheRequest &out_request) const {
        const char *ignored = "none";
        return BuildCacheRequest(out_request, ignored);
    }

    void ClearTimeoutArgumentForTest() {
        m_argsMap.erase(IAM_KEY_IDP_RESPONSE_TIMEOUT);
    }

    /** Exposes the bypass reason so each ineligible input is distinguishable. */
    bool BuildRequestForTest(CacheRequest &out_request,
                             const char *&out_reason) const {
        return BuildCacheRequest(out_request, out_reason);
    }

    void SetDurationArgumentForTest(const rs_string &in_duration) {
        m_argsMap[IAM_KEY_DURATION] = in_duration;
    }

    void SetTimeoutArgumentForTest(const rs_string &in_timeout) {
        m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT] = in_timeout;
    }

    int DurationForTest() const {
        return GetAssumeRoleDurationSeconds();
    }

    Aws::Auth::AWSCredentials AssumeRoleWithSamlRequest(
        const rs_string &in_assertion, const rs_string &in_role,
        const rs_string &in_principal) override {
        return BuildAwsCredentialsFromSts(
            StsResult(this, in_assertion, in_role, in_principal));
    }

    rs_string GetSamlAssertion() override {
        ++browserCalls;
        if (throwAuthentication) {
            IAMUtils::ThrowConnectionExceptionWithInfo(
                "browser-saml-probe-authentication-error");
        }
        rs_string xml =
            "<Response><Assertion><AttributeStatement>"
            "<Attribute Name=\"https://aws.amazon.com/SAML/Attributes/Role\">";
        if (!omitPreferredRoleFromAssertion) {
            xml +=
                "<AttributeValue>arn:aws:iam::123456789012:role/Preferred,"
                "arn:aws:iam::123456789012:saml-provider/Provider"
                "</AttributeValue>";
        }
        xml +=
            "<AttributeValue>arn:aws:iam::123456789012:role/Other,"
            "arn:aws:iam::123456789012:saml-provider/Provider</AttributeValue>"
            "</Attribute>"
            "<Attribute Name=\"https://redshift.amazon.com/SAML/Attributes/DbUser\">"
            "<AttributeValue>AssertedUser</AttributeValue></Attribute>"
            "<Attribute Name=\"https://redshift.amazon.com/SAML/Attributes/DbGroups\">";
        xml +=
            "<AttributeValue>GroupA</AttributeValue>"
            "<AttributeValue>skip</AttributeValue>"
            "<AttributeValue> GroupB </AttributeValue>"
            "</Attribute>";
        if (includeSamlFlags) {
            xml +=
                "<Attribute Name=\"https://redshift.amazon.com/SAML/Attributes/ForceLowercase\">"
                "<AttributeValue>true</AttributeValue></Attribute>"
                "<Attribute Name=\"https://redshift.amazon.com/SAML/Attributes/AutoCreate\">"
                "<AttributeValue>true</AttributeValue></Attribute>";
        }
        xml +=
            "<Marker>SAML-ASSERTION-MUST-NOT-PERSIST</Marker>"
            "</AttributeStatement></Assertion></Response>";
        Aws::Utils::ByteBuffer bytes(
            reinterpret_cast<const unsigned char*>(xml.data()), xml.size());
        Aws::Utils::Base64::Base64 base64;
        lastAssertion = base64.Encode(bytes);
        return lastAssertion;
    }

    static Aws::STS::Model::Credentials StsResult(
        void *in_context, const rs_string &in_assertion,
        const rs_string &in_role, const rs_string &in_principal) {
        ProbeProvider &provider =
            *static_cast<ProbeProvider*>(in_context);
        ++provider.stsCalls;
        provider.receivedAssertion = in_assertion;
        provider.receivedRole = in_role;
        provider.receivedPrincipal = in_principal;
        if (provider.throwSts) {
            IAMUtils::ThrowConnectionExceptionWithInfo(
                "browser-saml-probe-sts-error");
        }
        Aws::STS::Model::Credentials credentials;
        credentials.SetAccessKeyId(provider.accessKey);
        credentials.SetSecretAccessKey("SECRET-PROBE");
        credentials.SetSessionToken("SESSION-PROBE");
        credentials.SetExpiration(Aws::Utils::DateTime(provider.expiration));
        return credentials;
    }

    int browserCalls = 0;
    int stsCalls = 0;
    int64_t expiration;
    rs_string accessKey;
    rs_string lastAssertion;
    rs_string receivedAssertion;
    rs_string receivedRole;
    rs_string receivedPrincipal;
    /** Emits an assertion that does not carry the configured role. */
    bool omitPreferredRoleFromAssertion = false;
    bool throwAuthentication = false;
    bool throwSts = false;
    bool includeSamlFlags = true;
};

template <std::size_t DestinationSize, std::size_t SourceSize>
void CopyLiteral(char (&out_destination)[DestinationSize],
                 const char (&in_source)[SourceSize]) {
    static_assert(SourceSize <= DestinationSize,
                  "test literal exceeds destination field");
    std::copy(in_source, in_source + SourceSize, out_destination);
}

class IamSettingsProbe final : public ::RsIamHelper {
  public:
    static void Set(bool in_isIamAuth,
                    RS_IAM_CONN_PROPS_INFO *in_iamProperties,
                    RsSettings &out_settings) {
        SetIamSettings(in_isIamAuth, in_iamProperties, nullptr, out_settings);
    }

    static void Populate(RS_IAM_CONN_PROPS_INFO &io_properties,
                         RsSettings &out_settings) {
        Set(true, &io_properties, out_settings);
    }
};

class IamClientProbe final : public RedshiftODBC::RsIamClient {
  public:
    explicit IamClientProbe(const RsSettings &in_settings)
        : RsIamClient(in_settings) {}

    IAMConfiguration CreateConfiguration(const rs_string &in_authType) {
        return CreateIAMConfiguration(in_authType);
    }

    IAMConfiguration BuildPluginConfiguration() {
        return CreateConfiguration(IAM_AUTH_TYPE_PLUGIN);
    }
};

void Attach(ProbeProvider &io_provider, const ProbeEnvironment &in_env) {
    std::unique_ptr<PersistentAuthCacheRuntime> runtime = in_env.Runtime();
    Require(runtime != nullptr, "runtime construction failed");
    io_provider.SetRuntimeForTest(std::move(runtime));
}

bool CredentialsEqual(const Aws::Auth::AWSCredentials &in_credentials,
                      const rs_string &in_accessKey, int64_t in_expiration) {
    return in_credentials.GetAWSAccessKeyId() == in_accessKey &&
           in_credentials.GetAWSSecretKey() == "SECRET-PROBE" &&
           in_credentials.GetSessionToken() == "SESSION-PROBE" &&
           in_credentials.GetExpiration().Millis() == in_expiration;
}

bool Contains(const std::vector<uint8_t> &in_bytes,
              const std::string &in_text) {
    return !in_text.empty() &&
           std::search(in_bytes.begin(), in_bytes.end(), in_text.begin(),
                       in_text.end()) != in_bytes.end();
}

void ColdWarmExpiry() {
    ProbeEnvironment env;
    IAMConfiguration config = BaseConfig();
    const int64_t expiration = env.clock->utcMillis + 3600000;

    ProbeProvider cold(config, expiration, "AKIA-COLD");
    Attach(cold, env);
    const Aws::Auth::AWSCredentials coldCredentials =
        cold.GetAWSCredentials();
    Require(CredentialsEqual(coldCredentials, "AKIA-COLD", expiration),
            "cold credentials or exact expiration changed");
    Require(cold.browserCalls == 1 && cold.stsCalls == 1,
            "cold flow did not authenticate exactly once");
    Require(env.store->RecordCount() == 1,
            "cold flow did not persist one entry");

    const int64_t expirationMargin = kMinimumRemainingLifetimeMillis;
    env.clock->utcMillis = expiration - expirationMargin;
    ProbeProvider warm(config, expiration, "AKIA-UNUSED");
    Attach(warm, env);
    const Aws::Auth::AWSCredentials warmCredentials =
        warm.GetAWSCredentials();
    Require(CredentialsEqual(warmCredentials, "AKIA-COLD", expiration),
            "warm flow did not restore exact credentials and expiration");
    Require(warm.browserCalls == 0 && warm.stsCalls == 0,
            "warm flow opened browser or called STS");
    Require(warm.GetAWSCredentials().GetExpiration().Millis() == expiration,
            "provider-local holder lost exact expiration");

    env.clock->utcMillis = expiration - expirationMargin + 1;
    ProbeProvider expired(config, expiration + 7200000, "AKIA-REFRESHED");
    Attach(expired, env);
    const Aws::Auth::AWSCredentials refreshed =
        expired.GetAWSCredentials();
    Require(CredentialsEqual(refreshed, "AKIA-REFRESHED",
                             expiration + 7200000),
            "expiration margin did not refresh");
    Require(expired.browserCalls == 1 && expired.stsCalls == 1,
            "near-expiry flow did not authenticate exactly once");
}

void SeparationRestore() {
    ProbeEnvironment env;
    IAMConfiguration config = BaseConfig();
    const int64_t expiration = env.clock->utcMillis + 3600000;

    ProbeProvider first(config, expiration, "AKIA-FIRST");
    Attach(first, env);
    first.GetAWSCredentials();

    ProbeProvider durationOverride(config, expiration, "AKIA-DURATION");
    durationOverride.SetDurationArgumentForTest("900");
    CacheRequest originalDurationRequest;
    CacheRequest overrideDurationRequest;
    Require(first.BuildRequestForTest(originalDurationRequest) &&
                durationOverride.BuildRequestForTest(overrideDurationRequest) &&
                durationOverride.DurationForTest() == 900 &&
                originalDurationRequest.context !=
                    overrideDurationRequest.context,
            "cache context did not use the STS duration source");

    ProbeProvider timeoutOverride(config, expiration, "AKIA-TIMEOUT");
    timeoutOverride.SetTimeoutArgumentForTest("37");
    CacheRequest timeoutRequest;
    Require(timeoutOverride.BuildRequestForTest(timeoutRequest) &&
                timeoutRequest.idpResponseTimeoutSeconds == 37,
            "cache lock timeout did not use the browser timeout source");

    ProbeProvider warm(config, expiration, "AKIA-UNUSED");
    Attach(warm, env);
    Redshift::IamSupport::IAMCredentials restored = warm.GetIAMCredentials();
    Require(warm.browserCalls == 0 && warm.stsCalls == 0,
            "same context did not hit");
    Require(restored.GetDbUser() == "SamlUser",
            "effective DbUser changed on restore");
    Require(restored.GetDbGroups() == "  Alpha,,Beta,\tGamma ",
            "effective DbGroups bytes changed on restore");
    Require(restored.GetForceLowercase() && restored.GetAutoCreate(),
            "effective flags changed on restore");

    ProbeEnvironment mixedEnv;
    IAMConfiguration mixedConfig = BaseConfig();
    mixedConfig.SetForceLowercase(true);
    mixedConfig.SetAutoCreate(false);
    ProbeProvider mixedFresh(mixedConfig, expiration, "AKIA-MIXED");
    mixedFresh.includeSamlFlags = false;
    Attach(mixedFresh, mixedEnv);
    const Redshift::IamSupport::IAMCredentials mixedCold =
        mixedFresh.GetIAMCredentials();
    Require(mixedCold.GetForceLowercase() &&
                !mixedCold.GetAutoCreate(),
            "mixed effective flags changed on cold acquisition");
    ProbeProvider mixedWarm(mixedConfig, expiration, "AKIA-UNUSED");
    Attach(mixedWarm, mixedEnv);
    const Redshift::IamSupport::IAMCredentials mixedRestored =
        mixedWarm.GetIAMCredentials();
    Require(mixedRestored.GetForceLowercase() &&
                !mixedRestored.GetAutoCreate() &&
                mixedWarm.browserCalls == 0,
            "mixed effective flags changed on restore");

    CacheRequest mixedRequest;
    Require(mixedFresh.BuildRequestForTest(mixedRequest),
            "mixed-flag context unavailable");
    const std::optional<Digest> mixedFingerprint =
        ContextFingerprint(mixedRequest.context);
    const std::vector<uint8_t> *mixedRecord = mixedEnv.store->OneRecord();
    AuthState mixedState;
    WriteId mixedWriteId{};
    Require(mixedFingerprint && mixedRecord &&
                DecodeRecord(mixedRecord->data(), mixedRecord->size(),
                             AuthMethod::BrowserSaml, *mixedFingerprint,
                             mixedState, mixedWriteId) == RecordStatus::Ok &&
                mixedState.forceLowercase && !mixedState.autoCreate,
            "persisted mixed flags changed");

    IAMConfiguration preferred = config;
    preferred.SetPreferredRole("arn:aws:iam::123456789012:role/Other");
    ProbeProvider otherRole(preferred, expiration, "AKIA-ROLE");
    Attach(otherRole, env);
    otherRole.GetAWSCredentials();
    Require(otherRole.browserCalls == 1 &&
                otherRole.receivedRole ==
                    "arn:aws:iam::123456789012:role/Other",
            "preferred_role did not select a distinct role context");

    IAMConfiguration target = config;
    target.SetClusterId("cluster-two");
    ProbeProvider otherTarget(target, expiration, "AKIA-TARGET");
    Attach(otherTarget, env);
    otherTarget.GetAWSCredentials();
    Require(otherTarget.browserCalls == 1,
            "target did not select a distinct context");

    Require(env.store->RecordCount() == 3,
            "separated contexts did not produce three entries");

    CacheRequest request;
    Require(first.BuildRequestForTest(request),
            "could not rebuild first context");
    const std::optional<Digest> fingerprint =
        ContextFingerprint(request.context);
    const std::vector<uint8_t> *record = env.store->OneRecord();
    Require(fingerprint && record, "record inspection setup failed");
    AuthState decoded;
    WriteId writeId{};
    bool foundSelected = false;
    for (const auto &item : env.store->values) {
        if (item.first.compare(0, 6, "entry.") != 0) {
            continue;
        }
        if (DecodeRecord(item.second.data(), item.second.size(),
                         AuthMethod::BrowserSaml, *fingerprint, decoded,
                         writeId) == RecordStatus::Ok) {
            foundSelected = true;
            break;
        }
    }
    Require(foundSelected && decoded.roleArn == first.receivedRole &&
                decoded.principalArn == first.receivedPrincipal &&
                first.receivedRole ==
                    "arn:aws:iam::123456789012:role/Preferred" &&
                first.receivedPrincipal ==
                    "arn:aws:iam::123456789012:saml-provider/Provider",
            "selected role/principal were not persisted exactly");
}

std::string DirectAuthenticationError(const char *in_message) {
    try {
        IAMUtils::ThrowConnectionExceptionWithInfo(in_message);
    } catch (const RsErrorException &error) {
        return error.what();
    }
    return std::string();
}

void FailuresErrors() {
    const int64_t expiration = 1700003600000LL;

    ProbeEnvironment unavailable;
    unavailable.store->unavailableReads = true;
    ProbeProvider fallback(BaseConfig(), expiration, "AKIA-FALLBACK");
    Attach(fallback, unavailable);
    fallback.GetAWSCredentials();
    Require(fallback.browserCalls == 1 && fallback.stsCalls == 1,
            "pre-auth cache failure authenticated more than once");

    ProbeEnvironment ineligibleEnv;
    IAMConfiguration ineligibleConfig = BaseConfig();
    ineligibleConfig.SetDatabase("");
    ProbeProvider ineligible(ineligibleConfig, expiration,
                             "AKIA-INELIGIBLE");
    Attach(ineligible, ineligibleEnv);
    ineligible.GetAWSCredentials();
    Require(ineligible.browserCalls == 1 && ineligible.stsCalls == 1 &&
                ineligibleEnv.store->RecordCount() == 0,
            "ineligible context did not bypass exactly once");

    ProbeEnvironment writeFailure;
    writeFailure.store->failEntryReplace = true;
    ProbeProvider postAuth(BaseConfig(), expiration, "AKIA-POST-AUTH");
    Attach(postAuth, writeFailure);
    postAuth.GetAWSCredentials();
    Require(postAuth.browserCalls == 1 && postAuth.stsCalls == 1,
            "post-auth cache failure opened a second browser");
    Require(postAuth.GetAWSCredentials().GetAWSAccessKeyId() ==
                "AKIA-POST-AUTH" && postAuth.browserCalls == 1 &&
                postAuth.stsCalls == 1,
            "post-auth cache failure did not serve fresh credentials once");

    ProbeEnvironment alreadyExpired;
    ProbeProvider expiredFresh(BaseConfig(), alreadyExpired.clock->utcMillis,
                               "AKIA-EXPIRED-FRESH");
    Attach(expiredFresh, alreadyExpired);
    const Aws::Auth::AWSCredentials expiredCredentials =
        expiredFresh.GetAWSCredentials();
    Require(expiredCredentials.GetAWSAccessKeyId() ==
                "AKIA-EXPIRED-FRESH" && expiredFresh.browserCalls == 1 &&
                expiredFresh.stsCalls == 1 &&
                alreadyExpired.store->RecordCount() == 0,
            "expired fresh session was not returned once without persistence");

    ProbeEnvironment incompleteState;
    ProbeProvider incomplete(BaseConfig(), expiration, "");
    Attach(incomplete, incompleteState);
    const Aws::Auth::AWSCredentials incompleteCredentials =
        incomplete.GetAWSCredentials();
    Require(incompleteCredentials.GetAWSAccessKeyId().empty() &&
                incomplete.browserCalls == 1 && incomplete.stsCalls == 1,
            "incomplete fresh credentials opened a second browser");

    ProbeEnvironment authFailure;
    ProbeProvider failing(BaseConfig(), expiration);
    failing.throwAuthentication = true;
    Attach(failing, authFailure);
    const std::string expected = DirectAuthenticationError(
        "browser-saml-probe-authentication-error");
    bool caughtExactType = false;
    try {
        failing.GetAWSCredentials();
    } catch (const RsErrorException &error) {
        caughtExactType = expected == error.what();
    } catch (...) {
        throw ProbeFailure("authentication error type changed");
    }
    Require(caughtExactType, "authentication error message changed");
    Require(failing.browserCalls == 1 && failing.stsCalls == 0,
            "authentication error retried or reached STS");

    ProbeEnvironment stsFailure;
    ProbeProvider failingSts(BaseConfig(), expiration);
    failingSts.throwSts = true;
    Attach(failingSts, stsFailure);
    const std::string expectedSts = DirectAuthenticationError(
        "browser-saml-probe-sts-error");
    caughtExactType = false;
    try {
        failingSts.GetAWSCredentials();
    } catch (const RsErrorException &error) {
        caughtExactType = expectedSts == error.what();
    } catch (...) {
        throw ProbeFailure("STS error type changed");
    }
    Require(caughtExactType, "STS error message changed");
    Require(failingSts.browserCalls == 1 && failingSts.stsCalls == 1,
            "STS error retried authentication");
}

void SettingsPropagation() {
    RS_IAM_CONN_PROPS_INFO properties{};
    CopyLiteral(properties.szAuthType, "Plugin");
    CopyLiteral(properties.szPluginName, "BrowserSAML");
    CopyLiteral(properties.szHost,
                "cluster.account.us-west-2.redshift.amazonaws.com");
    CopyLiteral(properties.szPort, "5439");
    CopyLiteral(properties.szDatabase, "analytics");
    properties.isEnablePersistentCache = true;
    properties.isDisableCache = true;
    properties.isGroupFederation = true;

    RsSettings settings;
    IamSettingsProbe::Populate(properties, settings);
    Require(settings.m_enablePersistentCache && settings.m_disableCache &&
                settings.m_database == "analytics" &&
                settings.m_groupFederation,
            "connection properties did not reach IAM settings");

    IamClientProbe client(settings);
    const IAMConfiguration config = client.BuildPluginConfiguration();
    Require(config.GetEnablePersistentCache() && config.GetDisableCache() &&
                config.GetDatabase() == "analytics" &&
                config.GetGroupFederation(),
            "IAM settings did not reach provider configuration");
}

void RuntimeFallback() {
    IAMConfiguration config = BaseConfig();
    const int64_t expiration = Aws::Utils::DateTime::Now().Millis() + 3600000;
    ProbeProvider provider(config, expiration, "AKIA-NO-RUNTIME");
    provider.SetRuntimeForTest(
        std::unique_ptr<PersistentAuthCacheRuntime>());

    const Aws::Auth::AWSCredentials credentials =
        provider.GetAWSCredentials();
    const Aws::Auth::AWSCredentials baseline(
        "AKIA-NO-RUNTIME", "SECRET-PROBE", "SESSION-PROBE");
    Require(CredentialsEqual(credentials, "AKIA-NO-RUNTIME",
                             baseline.GetExpiration().Millis()) &&
                provider.browserCalls == 1 && provider.stsCalls == 1,
            "enabled cache without a runtime changed fresh authentication");
}

/** Persistence requires a configured role that the assertion also offers. */
void PersistenceRequiresConfiguredRole() {
    // No configured role: ineligible before authentication, and a completed
    // connection stores nothing.
    ProbeEnvironment noRoleEnv;
    IAMConfiguration noRole = BaseConfig();
    noRole.SetPreferredRole("");
    const int64_t expiration = noRoleEnv.clock->utcMillis + 3600000;
    ProbeProvider unpinned(noRole, expiration, "AKIA-UNPINNED");
    Attach(unpinned, noRoleEnv);

    CacheRequest ineligible;
    const char *reason = "none";
    Require(!unpinned.BuildRequestForTest(ineligible, reason) &&
                std::string(reason) == "preferred_role_absent",
            "no configured role still produced a cache context, or the "
            "bypass reason did not name the missing setting");

    const Aws::Auth::AWSCredentials unpinnedCredentials =
        unpinned.GetAWSCredentials();
    Require(CredentialsEqual(unpinnedCredentials, "AKIA-UNPINNED",
                             expiration) &&
                unpinned.browserCalls == 1 && unpinned.stsCalls == 1,
            "no configured role changed the fresh authentication result");
    Require(noRoleEnv.store->RecordCount() == 0,
            "a session selected without a configured role was persisted");

    // Configured role absent from the assertion: the connection is refused,
    // so nothing reaches the cache.
    ProbeEnvironment mismatchEnv;
    ProbeProvider mismatch(BaseConfig(), mismatchEnv.clock->utcMillis + 3600000,
                           "AKIA-MISMATCH");
    mismatch.omitPreferredRoleFromAssertion = true;
    Attach(mismatch, mismatchEnv);
    bool refused = false;
    try {
        mismatch.GetAWSCredentials();
    } catch (const RsErrorException &) {
        refused = true;
    }
    Require(refused && mismatch.browserCalls == 1 &&
                mismatch.stsCalls == 0 &&
                mismatchEnv.store->RecordCount() == 0,
            "an assertion without the configured role was accepted, or was "
            "refused somewhere other than role selection");

    // Every ineligible input reports its own reason, so a bypass can be
    // told apart from a store or lock failure.
    CacheRequest timeoutRequest;
    const char *timeoutReason = "none";
    ProbeProvider absent(BaseConfig(), expiration, "AKIA-TIMEOUT");
    absent.ClearTimeoutArgumentForTest();
    Require(!absent.BuildRequestForTest(timeoutRequest, timeoutReason) &&
                std::string(timeoutReason) == "timeout_absent",
            "a missing browser timeout did not report its own reason");

    ProbeProvider zero(BaseConfig(), expiration, "AKIA-TIMEOUT");
    zero.SetTimeoutArgumentForTest("0");
    Require(!zero.BuildRequestForTest(timeoutRequest, timeoutReason) &&
                std::string(timeoutReason) == "timeout_invalid",
            "a nonpositive browser timeout did not report its own reason");

    ProbeProvider malformed(BaseConfig(), expiration, "AKIA-TIMEOUT");
    malformed.SetTimeoutArgumentForTest("not-a-number");
    Require(!malformed.BuildRequestForTest(timeoutRequest, timeoutReason) &&
                std::string(timeoutReason) == "timeout_malformed",
            "a malformed browser timeout did not report its own reason");

    // With no configured role the selected role is the lexicographically
    // smallest ARN the assertion offers, not the first listed. The fixture
    // lists role/Preferred before role/Other, so Other wins.
    Require(unpinned.receivedRole == "arn:aws:iam::123456789012:role/Other",
            "role selection is not lexicographic over the asserted ARNs");
}

void PostAuthPersistenceRejection() {
    ProbeEnvironment env;
    IAMConfiguration config = BaseConfig();
    // Configured groups so the effective list matches the request exactly and
    // the group count is the only reason this state is rejected.
    rs_string groups;
    for (std::size_t i = 0; i <= kMaxFinalContextGroups; ++i) {
        groups += (i == 0 ? "" : ",") + rs_string("g") + std::to_string(i);
    }
    config.SetDbGroups(groups);
    const int64_t expiration = env.clock->utcMillis + 3600000;
    ProbeProvider provider(config, expiration, "AKIA-TOO-MANY-GROUPS");
    Attach(provider, env);

    CacheRequest request;
    Require(provider.BuildRequestForTest(request),
            "an oversized configured group list was rejected before "
            "authentication, so this scenario no longer covers the post-auth "
            "check");
    const Aws::Auth::AWSCredentials credentials =
        provider.GetAWSCredentials();
    Require(CredentialsEqual(credentials, "AKIA-TOO-MANY-GROUPS",
                             expiration) &&
                provider.browserCalls == 1 && provider.stsCalls == 1,
            "post-auth state rejection changed fresh authentication");
    Require(provider.GetIAMCredentials().GetDbGroups() == groups,
            "the effective group list did not match the configured request");
    Require(env.store->RecordCount() == 0,
            "invalid final context was persisted");
}

/**
 * Verifies that identity the assertion supplies, rather than the connection,
 * is applied to the live connection but never persisted, because the
 * acquisition context binds only the requested values.
 */
void AssertionSuppliedIdentityIsNotPersisted() {
    const int64_t expiration = 1700000000000LL + 3600000;

    // Each case leaves exactly one field unconfigured, so the assertion is the
    // only source for it and no other field can explain the outcome.
    using Credentials = Redshift::IamSupport::IAMCredentials;
    struct Case final {
        const char *field;
        void (*Unconfigure)(IAMConfiguration &);
        bool (*AssertionApplied)(const Credentials &);
    };
    const Case cases[] = {
        {"db user",
         [](IAMConfiguration &io_config) { io_config.SetDbUser(""); },
         [](const Credentials &in_effective) {
             return in_effective.GetDbUser() == "AssertedUser";
         }},
        {"db groups",
         [](IAMConfiguration &io_config) { io_config.SetDbGroups(""); },
         [](const Credentials &in_effective) {
             return in_effective.GetDbGroups() == "GroupA, GroupB ";
         }},
        {"force lowercase",
         [](IAMConfiguration &io_config) {
             io_config.SetForceLowercase(false);
         },
         [](const Credentials &in_effective) {
             return in_effective.GetForceLowercase();
         }},
        {"auto create",
         [](IAMConfiguration &io_config) { io_config.SetAutoCreate(false); },
         [](const Credentials &in_effective) {
             return in_effective.GetAutoCreate();
         }}};

    for (const Case &item : cases) {
        const auto message = [&item](const char *in_detail) {
            return std::string(item.field) + ": " + in_detail;
        };

        ProbeEnvironment env;
        IAMConfiguration config = BaseConfig();
        item.Unconfigure(config);

        ProbeProvider cold(config, expiration, "AKIA-ASSERTED");
        Attach(cold, env);
        const Credentials effective = cold.GetIAMCredentials();
        Require(cold.browserCalls == 1 && cold.stsCalls == 1,
                message("an unconfigured field changed fresh authentication")
                    .c_str());

        // The connection still receives the assertion's value; only the cache
        // declines it.
        Require(item.AssertionApplied(effective),
                message("the assertion's value did not reach the live "
                        "connection")
                    .c_str());
        Require(env.store->RecordCount() == 0,
                message("a session whose identity came from the assertion "
                        "was persisted")
                    .c_str());

        // A second connection with the same settings signs in again rather
        // than restoring an entry it could not bind.
        ProbeProvider second(config, expiration, "AKIA-SECOND");
        Attach(second, env);
        second.GetAWSCredentials();
        Require(second.browserCalls == 1 && env.store->RecordCount() == 0,
                message("a later connection reused assertion-supplied "
                        "identity")
                    .c_str());
    }

    // Control: with every field configured the assertion changes nothing and
    // the same flow persists, so the four cases above turn on the source of
    // the value and not on authentication failing.
    ProbeEnvironment configuredEnv;
    ProbeProvider configured(BaseConfig(), expiration, "AKIA-CONFIGURED");
    Attach(configured, configuredEnv);
    configured.GetAWSCredentials();
    Require(configuredEnv.store->RecordCount() == 1,
            "a fully configured identity was not persisted");
}

/**
 * Verifies that the two credential paths which send no database user are
 * ineligible, because Redshift derives the database identity from the role
 * session there and no connection setting identifies it.
 */
void UnsupportedCredentialPathsAreNotPersisted() {
    const int64_t expiration = 1700000000000LL + 3600000;

    struct Case final {
        const char *reason;
        void (*Select)(IAMConfiguration &);
    };
    const Case cases[] = {
        {"group_federation",
         [](IAMConfiguration &io_config) {
             io_config.SetGroupFederation(true);
         }},
        {"serverless",
         [](IAMConfiguration &io_config) {
             io_config.SetIsServerless(true);
             io_config.SetWorkgroup("cluster-one");
         }}};

    for (const Case &item : cases) {
        const auto message = [&item](const char *in_detail) {
            return std::string(item.reason) + ": " + in_detail;
        };

        ProbeEnvironment env;
        // A fully configured identity, so only the credential path can make
        // this connection ineligible.
        IAMConfiguration config = BaseConfig();
        item.Select(config);

        ProbeProvider provider(config, expiration, "AKIA-PATH");
        Attach(provider, env);

        CacheRequest request;
        const char *reason = "none";
        Require(!provider.BuildRequestForTest(request, reason) &&
                    std::string(reason) == item.reason,
                message("the credential path produced a cache context, or "
                        "did not report its own bypass reason")
                    .c_str());

        const Aws::Auth::AWSCredentials credentials =
            provider.GetAWSCredentials();
        Require(CredentialsEqual(credentials, "AKIA-PATH", expiration) &&
                    provider.browserCalls == 1 && provider.stsCalls == 1,
                message("the credential path changed fresh authentication")
                    .c_str());
        Require(env.store->RecordCount() == 0,
                message("a session on this credential path was persisted")
                    .c_str());

        ProbeProvider second(config, expiration, "AKIA-SECOND");
        Attach(second, env);
        second.GetAWSCredentials();
        Require(second.browserCalls == 1 && env.store->RecordCount() == 0,
                message("a later connection reused this credential path")
                    .c_str());
    }

    // Control: the same settings without either path persist one entry, so
    // the cases above turn on the credential path and nothing else.
    ProbeEnvironment supportedEnv;
    ProbeProvider supported(BaseConfig(), expiration, "AKIA-SUPPORTED");
    Attach(supported, supportedEnv);
    supported.GetAWSCredentials();
    Require(supportedEnv.store->RecordCount() == 1,
            "the supported credential path did not persist");
}

void ConfiguredRegionContext() {
    IAMConfiguration configured = BaseConfig();
    ProbeProvider configuredProvider(configured, 1700003600000LL);

    CacheRequest configuredRequest;
    Require(configuredProvider.BuildRequestForTest(configuredRequest),
            "configured-region cache context was unavailable");
    const std::optional<std::vector<TaggedField>> configuredFields =
        ParseTaggedFields(configuredRequest.context.data() + 2,
                          configuredRequest.context.size() - 2,
                          kMaxContextFields, kMaxContextFieldBytes);
    Require(configuredFields.has_value(),
            "configured-region cache context was malformed");
    const auto configuredRegion = std::find_if(
        configuredFields->begin(), configuredFields->end(),
        [](const TaggedField &in_field) {
            return in_field.id == static_cast<uint16_t>(
                BrowserSamlContextField::Region);
        });
    const std::string expected = "us-west-2";
    Require(configuredRegion != configuredFields->end() &&
                (configuredRegion->flags & kFieldFlagAbsent) == 0 &&
                configuredRegion->size == expected.size() &&
                std::equal(configuredRegion->data,
                           configuredRegion->data + configuredRegion->size,
                           expected.begin()),
            "cache context omitted the configured STS region");

    IAMConfiguration unset = BaseConfig();
    unset.SetRegion("");
    unset.SetHost("cluster.example.invalid");
    unset.SetIsCname(false);
    ProbeProvider unsetProvider(unset, 1700003600000LL);
    CacheRequest unsetRequest;
    Require(unsetProvider.BuildRequestForTest(unsetRequest),
            "unset-region cache context was unavailable");
    const std::optional<std::vector<TaggedField>> unsetFields =
        ParseTaggedFields(unsetRequest.context.data() + 2,
                          unsetRequest.context.size() - 2,
                          kMaxContextFields, kMaxContextFieldBytes);
    Require(unsetFields.has_value(),
            "unset-region cache context was malformed");
    const auto unsetRegion = std::find_if(
        unsetFields->begin(), unsetFields->end(),
        [](const TaggedField &in_field) {
            return in_field.id == static_cast<uint16_t>(
                BrowserSamlContextField::Region);
        });
    Require(unsetRegion != unsetFields->end() &&
                (unsetRegion->flags & kFieldFlagAbsent) != 0,
            "cache context derived region from ambient state");
}

void ForbiddenMaterial() {
    ProbeEnvironment env;
    IAMConfiguration config = BaseConfig();
    config.SetPassword("IDP-PASSWORD-MUST-NOT-PERSIST");
    config.SetHTTPSProxyPassword("PROXY-PASSWORD-MUST-NOT-PERSIST");
    const int64_t expiration = env.clock->utcMillis + 3600000;
    ProbeProvider provider(config, expiration, "AKIA-ALLOWED");
    Attach(provider, env);
    provider.GetAWSCredentials();

    CacheRequest request;
    Require(provider.BuildRequestForTest(request),
            "context unavailable for persisted-material check");
    const std::vector<uint8_t> *record = env.store->OneRecord();
    Require(record != nullptr, "record missing for persisted-material check");

    const std::vector<std::string> forbidden = {
        "IDP-PASSWORD-MUST-NOT-PERSIST",
        "PROXY-PASSWORD-MUST-NOT-PERSIST",
        "SAML-ASSERTION-MUST-NOT-PERSIST",
        provider.lastAssertion};
    for (const std::string &value : forbidden) {
        Require(!Contains(request.context, value),
                "forbidden material appeared in context");
        for (const auto &item : env.store->values) {
            Require(!Contains(item.second, value),
                    "forbidden material appeared in stored item");
        }
    }
    Require(Contains(*record, "AKIA-ALLOWED") &&
                Contains(*record, "SECRET-PROBE") &&
                Contains(*record, "SESSION-PROBE"),
            "required temporary STS material was not persisted");
}

IAMConfiguration IdcConfig() {
    IAMConfiguration config;
    config.SetPluginName("BrowserIdcAuthPlugin");
    config.SetEnablePersistentCache(true);
    config.SetDisableCache(false);
    config.SetIssuerUrl(
        "https://identitycenter.amazonaws.com/ssoins-1234567890abcdef");
    config.SetIdcRegion("us-east-1");
    config.SetIdcClientDisplayName("Amazon Redshift ODBC driver");
    config.SetHost("cluster.account.us-east-1.redshift.amazonaws.com");
    config.SetDatabase("dev");
    config.SetListenPort(7890);
    config.SetIdpResponseTimeout(120);
    return config;
}

class IdcProbeProvider final : public BrowserIdcAuthPlugin {
  public:
    explicit IdcProbeProvider(const IAMConfiguration &in_config)
        : BrowserIdcAuthPlugin(in_config) {}

    void SetRuntimeForTest(
        std::unique_ptr<PersistentAuthCacheRuntime> in_runtime) {
        SetPersistentCacheRuntime(std::move(in_runtime));
    }

    bool BuildRequestForTest(CacheRequest &out_request) const {
        const char *ignored = "none";
        return BuildCacheRequest(out_request, ignored);
    }

    /** Exposes the bypass reason so each ineligible input can be told apart. */
    bool BuildRequestForTest(CacheRequest &out_request,
                             const char *&out_reason) const {
        return BuildCacheRequest(out_request, out_reason);
    }

    void SetTimeoutArgumentForTest(const rs_string &in_timeout) {
        m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT] = in_timeout;
    }

    void ClearTimeoutArgumentForTest() {
        m_argsMap.erase(IAM_KEY_IDP_RESPONSE_TIMEOUT);
    }

    bool RestoreStateForTest(AuthState &&io_state, rs_string &out_token) {
        return RestoreState(std::move(io_state), out_token);
    }

    std::string GetIdcToken() override {
        if (bypassResultValidation) {
            ++browserCalls;
            ++createTokenCalls;
            return token;
        }
        return ProcessCreateTokenResult(Acquire(this));
    }

    static Aws::SSOOIDC::Model::CreateTokenResult Acquire(void *in_context) {
        IdcProbeProvider &provider =
            *static_cast<IdcProbeProvider *>(in_context);
        ++provider.browserCalls;
        ++provider.createTokenCalls;
        if (provider.throwAuthentication) {
            IAMUtils::ThrowConnectionExceptionWithInfo(
                "browser-idc-probe-authentication-error");
        }
        Aws::SSOOIDC::Model::CreateTokenResult result;
        result.SetAccessToken(provider.token);
        if (provider.setExpiresIn) {
            result.SetExpiresIn(provider.expiresInSeconds);
        }
        if (!provider.refreshToken.empty()) {
            result.SetRefreshToken(provider.refreshToken);
        }
        return result;
    }

    int browserCalls = 0;
    int createTokenCalls = 0;
    rs_string token = "IDC-ACCESS-TOKEN-ONE";
    rs_string refreshToken;
    int expiresInSeconds = 3600;
    bool setExpiresIn = true;
    bool throwAuthentication = false;
    /** Returns the token without the CreateToken validation step. */
    bool bypassResultValidation = false;
};

void Attach(IdcProbeProvider &io_provider, const ProbeEnvironment &in_env) {
    std::unique_ptr<PersistentAuthCacheRuntime> runtime = in_env.Runtime();
    Require(runtime != nullptr, "IdC runtime construction failed");
    io_provider.SetRuntimeForTest(std::move(runtime));
}

void IdcColdWarmExpiry() {
    ProbeEnvironment env;
    const IAMConfiguration config = IdcConfig();

    IdcProbeProvider cold(config);
    Attach(cold, env);
    const int64_t before = Aws::Utils::DateTime::Now().Millis();
    Require(cold.GetAuthToken() == "IDC-ACCESS-TOKEN-ONE",
            "IdC cold token changed");
    const int64_t after = Aws::Utils::DateTime::Now().Millis();
    Require(cold.browserCalls == 1 && cold.createTokenCalls == 1,
            "IdC cold flow did not run browser/CreateToken once");
    const std::optional<int64_t> expiration =
        cold.GetReturnedTokenExpirationUtcMillis();
    Require(expiration && *expiration >= before + 3600000 &&
                *expiration <= after + 3600000,
            "IdC expiresIn was not converted from seconds to milliseconds");
    Require(env.store->RecordCount() == 1,
            "IdC cold flow did not persist one token");

    const int64_t expirationMargin = kMinimumRemainingLifetimeMillis;
    env.clock->utcMillis = *expiration - expirationMargin;
    IdcProbeProvider warm(config);
    warm.token = "IDC-UNUSED";
    Attach(warm, env);
    Require(warm.GetAuthToken() == "IDC-ACCESS-TOKEN-ONE",
            "IdC warm token was not restored");
    Require(warm.browserCalls == 0 && warm.createTokenCalls == 0,
            "IdC warm flow opened browser or called CreateToken");
    Require(warm.GetReturnedTokenExpirationUtcMillis() == expiration,
            "IdC warm expiration changed");

    env.clock->utcMillis = *expiration - expirationMargin + 1;
    IdcProbeProvider expired(config);
    expired.token = "IDC-ACCESS-TOKEN-TWO";
    expired.expiresInSeconds = 7200;
    Attach(expired, env);
    Require(expired.GetAuthToken() == "IDC-ACCESS-TOKEN-TWO",
            "IdC expiration margin did not refresh");
    Require(expired.browserCalls == 1 && expired.createTokenCalls == 1,
            "IdC near-expiry flow did not acquire exactly once");
    Require(env.store->RecordCount() == 1,
            "IdC expired flow did not replace its entry");
}

void IdcIsolationRestore() {
    ProbeEnvironment env;
    const IAMConfiguration config = IdcConfig();

    IdcProbeProvider first(config);
    Attach(first, env);
    first.GetAuthToken();

    IdcProbeProvider timeoutOverride(config);
    timeoutOverride.SetTimeoutArgumentForTest("37");
    CacheRequest timeoutRequest;
    Require(timeoutOverride.BuildRequestForTest(timeoutRequest) &&
                timeoutRequest.idpResponseTimeoutSeconds == 37,
            "IdC cache lock timeout did not use the browser timeout source");

    // One deadline must bound the sum of the salt-lock and entry-lock waits,
    // because the coordinator otherwise restarts the browser timeout for each.
    // Bracket the build so the bound is tight: a deadline of now plus one
    // second, or now plus two timeouts, must both fail.
    IdcProbeProvider deadlineProvider(config);
    deadlineProvider.SetTimeoutArgumentForTest("37");
    CacheRequest deadlineRequest;
    const SteadyTime beforeBuild = std::chrono::steady_clock::now();
    Require(deadlineProvider.BuildRequestForTest(deadlineRequest),
            "IdC deadline request could not be built");
    const SteadyTime afterBuild = std::chrono::steady_clock::now();
    Require(deadlineRequest.outerDeadline.has_value(),
            "IdC cache request carried no outer lock deadline");
    Require(*deadlineRequest.outerDeadline >=
                    beforeBuild + std::chrono::seconds(37) &&
                *deadlineRequest.outerDeadline <=
                    afterBuild + std::chrono::seconds(37),
            "IdC outer lock deadline was not exactly one browser timeout");

    IAMConfiguration firstDisplayConfig = config;
    firstDisplayConfig.SetIdcClientDisplayName("First IdC client");
    IAMConfiguration secondDisplayConfig = config;
    secondDisplayConfig.SetIdcClientDisplayName("Second IdC client");
    IdcProbeProvider firstDisplay(firstDisplayConfig);
    IdcProbeProvider secondDisplay(secondDisplayConfig);
    CacheRequest firstDisplayRequest;
    CacheRequest secondDisplayRequest;
    Require(firstDisplay.BuildRequestForTest(firstDisplayRequest) &&
                secondDisplay.BuildRequestForTest(secondDisplayRequest) &&
                firstDisplayRequest.context != secondDisplayRequest.context,
            "IdC instances shared the client display name");

    // Every separated context must authenticate once and add one entry.
    std::size_t expectedRecords = env.store->RecordCount();
    auto expectMiss = [&](const IAMConfiguration &in_config,
                          const char *in_message) {
        IdcProbeProvider provider(in_config);
        provider.token = "IDC-SEPARATED";
        Attach(provider, env);
        provider.GetAuthToken();
        ++expectedRecords;
        Require(provider.browserCalls == 1 &&
                    provider.createTokenCalls == 1 &&
                    env.store->RecordCount() == expectedRecords,
                in_message);
    };

    IAMConfiguration changed = config;
    changed.SetIssuerUrl(
        "https://identitycenter.amazonaws.com/ssoins-other");
    expectMiss(changed, "IdC issuer did not isolate entries");
    changed = config;
    changed.SetIdcRegion("us-west-2");
    expectMiss(changed, "IdC region did not isolate entries");
    changed = config;
    changed.SetIdcClientDisplayName("Other IdC client");
    expectMiss(changed, "IdC display name did not isolate entries");
    changed = config;
    changed.SetHost("other.account.us-east-1.redshift.amazonaws.com");
    expectMiss(changed, "IdC endpoint host did not isolate entries");
    changed = config;
    changed.SetDatabase("prod");
    expectMiss(changed, "IdC database did not isolate entries");

    IAMConfiguration samlConfig = BaseConfig();
    samlConfig.SetHost(config.GetHost());
    samlConfig.SetDatabase(config.GetDatabase());
    ProbeProvider saml(samlConfig,
                       env.clock->utcMillis + 3600000,
                       "AKIA-SAML-CROSS-PLUGIN");
    Attach(saml, env);
    saml.GetAWSCredentials();
    ++expectedRecords;
    Require(saml.browserCalls == 1 && saml.stsCalls == 1 &&
                env.store->RecordCount() == expectedRecords,
            "BrowserSAML reused an IdC entry");

    IdcProbeProvider restore(config);
    AuthState wrongKind;
    wrongKind.kind = CredentialKind::ExternalIdpAccessToken;
    wrongKind.expirationUtcMillis =
        Aws::Utils::DateTime::Now().Millis() + 3600000;
    wrongKind.accessToken = SecretBytes::FromString("WRONG-KIND");
    rs_string output;
    Require(!restore.RestoreStateForTest(std::move(wrongKind), output),
            "IdC restored an external IdP access token");

    AuthState identityCenter;
    identityCenter.kind = CredentialKind::IdentityCenterAccessToken;
    identityCenter.expirationUtcMillis =
        Aws::Utils::DateTime::Now().Millis() + 3600000;
    identityCenter.accessToken =
        SecretBytes::FromString("IDENTITY-CENTER-TOKEN");
    const int64_t expectedExpiration = identityCenter.expirationUtcMillis;
    Require(restore.RestoreStateForTest(
                std::move(identityCenter), output) &&
                output == "IDENTITY-CENTER-TOKEN" &&
                restore.GetReturnedTokenExpirationUtcMillis() ==
                    expectedExpiration,
            "IdC rejected a valid Identity Center access token");
}

void CheckIdcSettingsPropagation() {
    RS_IAM_CONN_PROPS_INFO props{};
    CopyLiteral(props.szPluginName, "BrowserIdcAuthPlugin");
    CopyLiteral(props.szAuthProfile, "profile-idc");
    CopyLiteral(props.szIssuerUrl,
                "https://identitycenter.amazonaws.com/ssoins-test");
    CopyLiteral(props.szIdcRegion, "us-east-1");
    props.isDisableCache = true;
    props.isEnablePersistentCache = true;

    RsSettings settings;
    IamSettingsProbe::Set(false, &props, settings);
    Require(!settings.m_disableCache &&
                settings.m_disablePersistentCache &&
                settings.m_enablePersistentCache &&
                settings.m_authProfile == "profile-idc",
            "IdC settings changed process cache or lost persistent policy");

    IamClientProbe client(settings);
    const IAMConfiguration config =
        client.CreateConfiguration(IAM_AUTH_TYPE_PLUGIN);
    Require(config.GetDisableCache() &&
                config.GetEnablePersistentCache() &&
                config.GetAuthProfile() == "profile-idc" &&
                !PersistentBrowserIdcCacheActivates(
                    config.GetPluginName(), config.GetAuthProfile(),
                    config.GetEnablePersistentCache(),
                    config.GetDisableCache()),
            "IdC persistent policy did not reach provider configuration");
}

/** Linux and macOS: persistence is enabled but no runtime is ever created. */
void CheckIdcNoRuntimeFallback() {
    IdcProbeProvider provider(IdcConfig());
    provider.SetRuntimeForTest(
        std::unique_ptr<PersistentAuthCacheRuntime>());
    Require(provider.GetAuthToken() == "IDC-ACCESS-TOKEN-ONE" &&
                provider.browserCalls == 1 &&
                provider.createTokenCalls == 1 &&
                provider.GetReturnedTokenExpirationUtcMillis().has_value(),
            "enabled cache without a runtime changed fresh authentication");
}

/** The browser timeout is the only lock-wait source, so it must be usable. */
void CheckIdcUnusableTimeoutBypass() {
    // Each ineligible input must report a distinct reason, so an operator who
    // enabled the cache and still sees a browser can tell what to fix.
    CacheRequest request;
    const char *reason = "none";

    IdcProbeProvider missing(IdcConfig());
    missing.ClearTimeoutArgumentForTest();
    Require(!missing.BuildRequestForTest(request, reason) &&
                std::string(reason) == "timeout_absent",
            "IdC accepted or misreported a missing browser timeout");

    IdcProbeProvider zero(IdcConfig());
    zero.SetTimeoutArgumentForTest("0");
    Require(!zero.BuildRequestForTest(request, reason) &&
                std::string(reason) == "timeout_invalid",
            "IdC accepted or misreported a nonpositive browser timeout");

    IdcProbeProvider malformed(IdcConfig());
    malformed.SetTimeoutArgumentForTest("not-a-number");
    Require(!malformed.BuildRequestForTest(request, reason) &&
                std::string(reason) == "timeout_malformed",
            "IdC accepted or misreported a malformed browser timeout");

    IAMConfiguration noDatabase = IdcConfig();
    noDatabase.SetDatabase("");
    IdcProbeProvider ineligibleContext(noDatabase);
    Require(!ineligibleContext.BuildRequestForTest(request, reason) &&
                std::string(reason) == "context",
            "IdC did not report an ineligible acquisition context");
}

void IdcFailuresErrors() {
    CheckIdcSettingsPropagation();
    CheckIdcNoRuntimeFallback();
    CheckIdcUnusableTimeoutBypass();
    ProbeEnvironment unavailable;
    unavailable.store->unavailableReads = true;
    IdcProbeProvider fallback(IdcConfig());
    Attach(fallback, unavailable);
    Require(fallback.GetAuthToken() == "IDC-ACCESS-TOKEN-ONE" &&
                fallback.browserCalls == 1 &&
                fallback.createTokenCalls == 1,
            "IdC unavailable cache authenticated more than once");

    ProbeEnvironment ineligibleEnv;
    IAMConfiguration ineligibleConfig = IdcConfig();
    ineligibleConfig.SetDatabase("");
    IdcProbeProvider ineligible(ineligibleConfig);
    Attach(ineligible, ineligibleEnv);
    Require(ineligible.GetAuthToken() == "IDC-ACCESS-TOKEN-ONE" &&
                ineligible.browserCalls == 1 &&
                ineligible.createTokenCalls == 1 &&
                ineligibleEnv.store->RecordCount() == 0,
            "IdC ineligible context did not bypass once");

    ProbeEnvironment writeFailure;
    writeFailure.store->failEntryReplace = true;
    IdcProbeProvider postAuth(IdcConfig());
    Attach(postAuth, writeFailure);
    Require(postAuth.GetAuthToken() == "IDC-ACCESS-TOKEN-ONE" &&
                postAuth.browserCalls == 1 &&
                postAuth.createTokenCalls == 1 &&
                writeFailure.store->RecordCount() == 0,
            "IdC post-auth cache failure repeated authentication");

    auto expectUnpersistedFresh = [](bool in_setExpiresIn,
                                     int in_expiresIn) {
        ProbeEnvironment invalidEnv;
        IdcProbeProvider provider(IdcConfig());
        provider.setExpiresIn = in_setExpiresIn;
        provider.expiresInSeconds = in_expiresIn;
        Attach(provider, invalidEnv);
        Require(provider.GetAuthToken() == "IDC-ACCESS-TOKEN-ONE" &&
                    provider.browserCalls == 1 &&
                    provider.createTokenCalls == 1 &&
                    !provider.GetReturnedTokenExpirationUtcMillis() &&
                    invalidEnv.store->RecordCount() == 0,
                "IdC invalid expiresIn did not return fresh token once");
    };
    expectUnpersistedFresh(false, 0);
    expectUnpersistedFresh(true, 0);
    expectUnpersistedFresh(true, -1);

    ProbeEnvironment emptyEnv;
    IdcProbeProvider empty(IdcConfig());
    empty.token.clear();
    Attach(empty, emptyEnv);
    const std::string expectedEmpty = DirectAuthenticationError(
        "IdC authentication failed : The credential token couldn't be created.");
    bool exact = false;
    try {
        empty.GetAuthToken();
    } catch (const RsErrorException &error) {
        exact = expectedEmpty == error.what();
    } catch (...) {
        throw ProbeFailure("IdC empty-token error type changed");
    }
    Require(exact && empty.browserCalls == 1 &&
                empty.createTokenCalls == 1,
            "IdC empty-token error changed or retried");

    // A derived acquisition seam that skips validation must not yield an
    // empty token to the caller through the cache's fresh path.
    ProbeEnvironment emptySeamEnv;
    IdcProbeProvider emptySeam(IdcConfig());
    emptySeam.bypassResultValidation = true;
    emptySeam.token.clear();
    Attach(emptySeam, emptySeamEnv);
    exact = false;
    try {
        emptySeam.GetAuthToken();
    } catch (const RsErrorException &error) {
        exact = expectedEmpty == error.what();
    } catch (...) {
        throw ProbeFailure("IdC empty acquisition-seam error type changed");
    }
    Require(exact && emptySeam.browserCalls == 1 &&
                emptySeamEnv.store->RecordCount() == 0,
            "IdC empty acquisition-seam token was not rejected");

    ProbeEnvironment authFailure;
    IdcProbeProvider failing(IdcConfig());
    failing.throwAuthentication = true;
    Attach(failing, authFailure);
    const std::string expected = DirectAuthenticationError(
        "browser-idc-probe-authentication-error");
    exact = false;
    try {
        failing.GetAuthToken();
    } catch (const RsErrorException &error) {
        exact = expected == error.what();
    } catch (...) {
        throw ProbeFailure("IdC authentication error type changed");
    }
    Require(exact && failing.browserCalls == 1 &&
                failing.createTokenCalls == 1,
            "IdC authentication error changed or retried");

    // The process cache must not outlive the issuer deadline minus the same
    // margin the persistent cache requires, or it serves tokens the
    // persistent tier just refused.
    // Pin the shared margin itself. Without this, reverting the constant to
    // the old five-second SDK grace period keeps every boundary test green
    // and silently reverts the BrowserSAML path too.
    Require(kMinimumRemainingLifetimeMillis == 5u * 60u * 1000u,
            "shared minimum remaining lifetime is no longer five minutes");

    const int64_t margin =
        static_cast<int64_t>(kMinimumRemainingLifetimeMillis);
    const int64_t issuerExpiration = 1700000000000LL;

    RedshiftODBC::RsCredentials clamped;
    clamped.SetExpirationTime(issuerExpiration + 60000);
    RedshiftODBC::RsIamClient::ApplyIssuerExpirationMargin(
        clamped, issuerExpiration, true);
    Require(clamped.GetExpirationTime() == issuerExpiration - margin,
            "IdC issuer expiration did not clamp to the reuse margin");

    // The gate itself: identical inputs with persistence inactive must leave
    // the existing window untouched. Deleting the gate fails here.
    RedshiftODBC::RsCredentials optedOut;
    optedOut.SetExpirationTime(issuerExpiration + 60000);
    RedshiftODBC::RsIamClient::ApplyIssuerExpirationMargin(
        optedOut, issuerExpiration, false);
    Require(optedOut.GetExpirationTime() == issuerExpiration + 60000,
            "inactive persistent cache still clamped the process cache");

    // No issuer expiry: the existing fixed window is left untouched.
    RedshiftODBC::RsCredentials untouched;
    untouched.SetExpirationTime(issuerExpiration + 60000);
    RedshiftODBC::RsIamClient::ApplyIssuerExpirationMargin(
        untouched, std::nullopt, true);
    Require(untouched.GetExpirationTime() == issuerExpiration + 60000,
            "absent issuer expiration changed the process-cache window");

    // Never extends a window that is already shorter than the clamp.
    RedshiftODBC::RsCredentials shorter;
    shorter.SetExpirationTime(issuerExpiration - margin - 1000);
    RedshiftODBC::RsIamClient::ApplyIssuerExpirationMargin(
        shorter, issuerExpiration, true);
    Require(shorter.GetExpirationTime() == issuerExpiration - margin - 1000,
            "issuer expiration extended a shorter process-cache window");

    // A deadline already inside the margin must produce a stale entry rather
    // than a reusable one.
    RedshiftODBC::RsCredentials stale;
    const int64_t nearExpiry = issuerExpiration + (margin / 2);
    stale.SetExpirationTime(issuerExpiration + 60000);
    RedshiftODBC::RsIamClient::ApplyIssuerExpirationMargin(stale, nearExpiry,
                                                           true);
    Require(stale.GetExpirationTime() < issuerExpiration,
            "issuer expiry inside the margin stayed reusable");

    // An opted-out plug-in still publishes its issuer expiry, so the gate is
    // the only thing keeping its process-cache window unchanged.
    IAMConfiguration disabledConfig = IdcConfig();
    disabledConfig.SetEnablePersistentCache(false);
    IdcProbeProvider disabled(disabledConfig);
    disabled.GetAuthToken();
    Require(disabled.GetReturnedTokenExpirationUtcMillis().has_value() &&
                !disabled.IsPersistentCacheActive(),
            "opted-out IdC connection changed its expiration reporting");
}

void IdcForbiddenMaterial() {
    ProbeEnvironment env;
    IAMConfiguration config = IdcConfig();
    config.SetPassword("IDC-PASSWORD-MUST-NOT-PERSIST");
    config.SetClientSecret("IDC-CLIENT-SECRET-MUST-NOT-PERSIST");
    config.SetHTTPSProxyPassword("IDC-PROXY-PASSWORD-MUST-NOT-PERSIST");
    config.SetListenPort(54321);
    config.SetClusterId("IDC-CLUSTER-MUST-NOT-PERSIST");
    config.SetWorkgroup("IDC-WORKGROUP-MUST-NOT-PERSIST");
    config.SetRegion("IDC-REDSHIFT-REGION-MUST-NOT-PERSIST");
    config.SetEndpointUrl("IDC-ENDPOINT-MUST-NOT-PERSIST");
    config.SetStsEndpointUrl("IDC-STS-ENDPOINT-MUST-NOT-PERSIST");

    IdcProbeProvider provider(config);
    provider.token = "IDC-ACCESS-TOKEN-ALLOWED";
    provider.refreshToken = "IDC-REFRESH-TOKEN-MUST-NOT-PERSIST";
    Attach(provider, env);
    provider.GetAuthToken();

    CacheRequest request;
    Require(provider.BuildRequestForTest(request),
            "IdC request unavailable for material check");
    const std::vector<uint8_t> *record = env.store->OneRecord();
    Require(record != nullptr, "IdC persisted record missing");
    const std::vector<std::string> forbidden = {
        "IDC-PASSWORD-MUST-NOT-PERSIST",
        "IDC-CLIENT-SECRET-MUST-NOT-PERSIST",
        "IDC-PROXY-PASSWORD-MUST-NOT-PERSIST",
        "54321",
        "IDC-CLUSTER-MUST-NOT-PERSIST",
        "IDC-WORKGROUP-MUST-NOT-PERSIST",
        "IDC-REDSHIFT-REGION-MUST-NOT-PERSIST",
        "IDC-ENDPOINT-MUST-NOT-PERSIST",
        "IDC-STS-ENDPOINT-MUST-NOT-PERSIST",
        "IDC-REFRESH-TOKEN-MUST-NOT-PERSIST"};
    for (const std::string &value : forbidden) {
        Require(!Contains(request.context, value),
                "forbidden IdC material appeared in context");
        for (const auto &item : env.store->values) {
            Require(!Contains(item.second, value),
                    "forbidden IdC material appeared in stored item");
        }
    }

    const std::optional<Digest> fingerprint =
        ContextFingerprint(request.context);
    AuthState decoded;
    WriteId writeId{};
    Require(fingerprint &&
                DecodeRecord(record->data(), record->size(),
                             AuthMethod::BrowserIdc, *fingerprint,
                             decoded, writeId) == RecordStatus::Ok,
            "IdC persisted record did not decode");
    Require(decoded.kind == CredentialKind::IdentityCenterAccessToken &&
                decoded.expirationUtcMillis ==
                    *provider.GetReturnedTokenExpirationUtcMillis() &&
                Contains(*record, "IDC-ACCESS-TOKEN-ALLOWED") &&
                decoded.accessKeyId.Empty() &&
                decoded.secretAccessKey.Empty() &&
                decoded.sessionToken.Empty() && decoded.dbUser.empty() &&
                decoded.dbGroups.empty() && decoded.roleArn.empty() &&
                decoded.principalArn.empty(),
            "IdC record contained more than the access token and expiration");
}

void RunScenario(int in_scenario) {
    switch (in_scenario) {
    case RS_BROWSER_SAML_PROBE_COLD_WARM_EXPIRY:
        ColdWarmExpiry();
        return;
    case RS_BROWSER_SAML_PROBE_SEPARATION_RESTORE:
        SeparationRestore();
        return;
    case RS_BROWSER_SAML_PROBE_FAILURES_ERRORS:
        FailuresErrors();
        return;
    case RS_BROWSER_SAML_PROBE_FORBIDDEN_MATERIAL:
        ForbiddenMaterial();
        return;
    case RS_BROWSER_SAML_PROBE_SETTINGS_PROPAGATION:
        SettingsPropagation();
        return;
    case RS_BROWSER_SAML_PROBE_RUNTIME_FALLBACK:
        RuntimeFallback();
        return;
    case RS_BROWSER_SAML_PROBE_POST_AUTH_REJECTION:
        PostAuthPersistenceRejection();
        return;
    case RS_BROWSER_SAML_PROBE_CONFIGURED_REGION:
        ConfiguredRegionContext();
        return;
    case RS_BROWSER_IDC_PROBE_COLD_WARM_EXPIRY:
        IdcColdWarmExpiry();
        return;
    case RS_BROWSER_IDC_PROBE_ISOLATION_RESTORE:
        IdcIsolationRestore();
        return;
    case RS_BROWSER_IDC_PROBE_FAILURES_ERRORS:
        IdcFailuresErrors();
        return;
    case RS_BROWSER_IDC_PROBE_FORBIDDEN_MATERIAL:
        IdcForbiddenMaterial();
        return;
    case RS_BROWSER_SAML_PROBE_REQUIRES_ROLE:
        PersistenceRequiresConfiguredRole();
        return;
    case RS_BROWSER_SAML_PROBE_ASSERTED_IDENTITY:
        AssertionSuppliedIdentityIsNotPersisted();
        return;
    case RS_BROWSER_SAML_PROBE_UNSUPPORTED_PATHS:
        UnsupportedCredentialPathsAreNotPersisted();
        return;
    default:
        throw ProbeFailure("unknown browser cache probe scenario");
    }
}

} // namespace
} // namespace IamSupport
} // namespace Redshift

extern "C" int RS_BrowserSamlCacheTestProbe(int in_scenario, char *out_error,
                                             std::size_t in_errorSize) {
    try {
        Redshift::IamSupport::RunScenario(in_scenario);
        if (out_error != nullptr && in_errorSize > 0) {
            out_error[0] = '\0';
        }
        return 0;
    } catch (const std::exception &error) {
        if (out_error != nullptr && in_errorSize > 0) {
            std::strncpy(out_error, error.what(), in_errorSize - 1);
            out_error[in_errorSize - 1] = '\0';
        }
        return 1;
    } catch (...) {
        if (out_error != nullptr && in_errorSize > 0) {
            const char message[] = "unknown browser cache probe failure";
            std::strncpy(out_error, message, in_errorSize - 1);
            out_error[in_errorSize - 1] = '\0';
        }
        return 1;
    }
}
