#ifndef _CREDENTIAL_CACHE_H_
#define _CREDENTIAL_CACHE_H_

#include "rs_string.h"

#include <chrono>
#include <cstdint>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace Redshift
{
namespace IamSupport
{
    /// @brief Storage for the caches the driver keeps for authentication results.
    ///
    /// These caches live for as long as the driver is loaded and are shared by every
    /// connection it serves, so they need three properties a plain map does not give:
    ///
    /// - A bound. One entry is kept per distinct set of credential-determining
    ///   parameters, so an application connecting on behalf of many end users produces
    ///   many entries. The least recently used entry is dropped once the bound is
    ///   reached, and entries that have passed their expiration are discarded as new
    ///   ones are stored, rather than being held until the bound evicts them.
    ///
    /// - Thread safety. The cache is reached from every connection in the process, and
    ///   connections are not serialized against each other.
    ///
    /// - Expiration applied on read. An entry whose expiration has passed is never
    ///   handed out, and is removed when it is found.
    ///
    /// @tparam ValueType   The cached value type. Must be copy-assignable.
    template <typename ValueType>
    class CredentialCache
    {
    public:
        /// Default number of entries held per cache. An entry holds one set of
        /// credentials, and an application serving many distinct end users benefits from
        /// reuse across a working set of this size while the cache stays bounded.
        static constexpr size_t DEFAULT_MAX_ENTRIES = 256;

        /// @brief Constructor.
        ///
        /// @param in_maxEntries    Maximum number of entries held. Values below one are
        ///                         treated as one.
        explicit CredentialCache(size_t in_maxEntries = DEFAULT_MAX_ENTRIES)
            : m_maxEntries(in_maxEntries < 1 ? 1 : in_maxEntries)
        {
        }

        /// @brief Look up an entry, marking it as the most recently used one.
        ///
        /// An entry whose expiration has passed is removed and reported as a miss.
        ///
        /// @param in_key       The cache key.
        /// @param out_value    The cached value, set only when this returns true.
        ///
        /// @return true if a live entry was found, else false.
        bool Get(const rs_string& in_key, ValueType& out_value)
        {
            std::lock_guard<std::mutex> guard(m_mutex);

            typename IndexMap::iterator indexItr = m_index.find(in_key);
            if (indexItr == m_index.end())
            {
                return false;
            }

            if (IsExpired(indexItr->second->second.m_expirationMillis))
            {
                m_entries.erase(indexItr->second);
                m_index.erase(indexItr);

                return false;
            }

            m_entries.splice(m_entries.begin(), m_entries, indexItr->second);
            out_value = indexItr->second->second.m_value;

            return true;
        }

        /// @brief Store an entry, first discarding every entry that has expired.
        ///
        /// A value whose expiration has already passed is not stored: it could never be
        /// handed out, and it would take the place of an entry that can be.
        ///
        /// @param in_key                   The cache key.
        /// @param in_value                 The value to store.
        /// @param in_expirationMillis      Expiration of the value, in milliseconds since
        ///                                 the epoch. A value at or before the current
        ///                                 time is never handed out.
        void Put(const rs_string& in_key, const ValueType& in_value, int64_t in_expirationMillis)
        {
            std::lock_guard<std::mutex> guard(m_mutex);

            if (IsExpired(in_expirationMillis))
            {
                /* Whatever is held for this key is left where it is: the value being
                   offered says nothing about it, and if it is still live a later
                   connection can use it. A stale one is dropped on the next read. */
                return;
            }

            PurgeExpired(in_key);

            typename IndexMap::iterator indexItr = m_index.find(in_key);
            if (indexItr != m_index.end())
            {
                indexItr->second->second.m_value = in_value;
                indexItr->second->second.m_expirationMillis = in_expirationMillis;
                m_entries.splice(m_entries.begin(), m_entries, indexItr->second);

                return;
            }

            Entry entry;
            entry.m_value = in_value;
            entry.m_expirationMillis = in_expirationMillis;

            m_entries.push_front(std::make_pair(in_key, entry));

            /* A node the index does not name is unreachable, uncounted by Size() so outside
               the bound, and never purged or evicted - it would hold a credential copy for
               the life of the loaded driver. */
            try
            {
                m_index[in_key] = m_entries.begin();
            }
            catch (...)
            {
                m_entries.pop_front();
                throw;
            }

            while (m_index.size() > m_maxEntries)
            {
                typename EntryList::iterator oldest = m_entries.end();
                --oldest;

                EraseIndexFor(oldest);
                m_entries.pop_back();
            }
        }

        /// @brief Remove an entry, if it is present.
        ///
        /// @param in_key   The cache key.
        void Erase(const rs_string& in_key)
        {
            std::lock_guard<std::mutex> guard(m_mutex);

            typename IndexMap::iterator indexItr = m_index.find(in_key);
            if (indexItr != m_index.end())
            {
                m_entries.erase(indexItr->second);
                m_index.erase(indexItr);
            }
        }

        /// @brief Whether a live entry is held for the given key, without changing which
        ///        entry is the most recently used one.
        ///
        /// @param in_key   The cache key.
        ///
        /// @return true if a live entry is held, else false.
        bool Contains(const rs_string& in_key) const
        {
            std::lock_guard<std::mutex> guard(m_mutex);

            typename IndexMap::const_iterator indexItr = m_index.find(in_key);

            return indexItr != m_index.end()
                && !IsExpired(indexItr->second->second.m_expirationMillis);
        }

        /// @brief The number of entries held, including any that have expired but have
        ///        not been read or purged yet.
        ///
        /// @return The entry count.
        size_t Size() const
        {
            std::lock_guard<std::mutex> guard(m_mutex);

            return m_index.size();
        }

        /// @brief The maximum number of entries held.
        ///
        /// @return The entry bound.
        size_t GetMaxEntries() const
        {
            return m_maxEntries;
        }

        /// @brief Remove every entry.
        void Clear()
        {
            std::lock_guard<std::mutex> guard(m_mutex);

            m_entries.clear();
            m_index.clear();
        }

    private:
        struct Entry
        {
            ValueType m_value;
            int64_t m_expirationMillis = 0;
        };

        /// Most recently used entry first.
        typedef std::list<std::pair<rs_string, Entry> > EntryList;
        typedef std::unordered_map<rs_string, typename EntryList::iterator> IndexMap;

        /// @brief Whether the given expiration has passed.
        static bool IsExpired(int64_t in_expirationMillis)
        {
            return in_expirationMillis <= NowMillis();
        }

        /// @brief The current time in milliseconds since the epoch.
        static int64_t NowMillis()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        }

        /// @brief Drop every expired entry other than the given key. Callers hold m_mutex.
        void PurgeExpired(const rs_string& in_keptKey)
        {
            typename EntryList::iterator entryItr = m_entries.begin();
            while (entryItr != m_entries.end())
            {
                if (entryItr->first != in_keptKey && IsExpired(entryItr->second.m_expirationMillis))
                {
                    EraseIndexFor(entryItr);
                    entryItr = m_entries.erase(entryItr);
                }
                else
                {
                    ++entryItr;
                }
            }
        }

        /// @brief Drop the index entry for the given node, if it is the node the index
        ///        holds for that key. Callers hold m_mutex.
        ///
        /// Erasing by key alone would take a live node's index with it if two nodes ever
        /// shared a key, leaving an entry no lookup can reach.
        ///
        /// @param in_entry     The node being removed.
        void EraseIndexFor(typename EntryList::iterator in_entry)
        {
            typename IndexMap::iterator indexItr = m_index.find(in_entry->first);
            if (indexItr != m_index.end() && indexItr->second == in_entry)
            {
                m_index.erase(indexItr);
            }
        }

        mutable std::mutex m_mutex;
        EntryList m_entries;
        IndexMap m_index;
        const size_t m_maxEntries;
    };
}
}

#endif
