#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace Slic3r::GUI {
// Roll back all tracked files, including the index and version receipts. On a
// restore failure retain backups and report their location for manual recovery.
class ProfileFileTransaction {
public:
    using Path = std::filesystem::path;
    using Reporter = std::function<void(const std::string&)>;
    explicit ProfileFileTransaction(Path backup_root, Reporter reporter = {})
        : m_backup_root(std::move(backup_root)), m_report(std::move(reporter))
    {
        std::filesystem::create_directories(m_backup_root);
    }
    ProfileFileTransaction(const ProfileFileTransaction&) = delete;
    ProfileFileTransaction& operator=(const ProfileFileTransaction&) = delete;
    ~ProfileFileTransaction() noexcept
    {
        bool restored = true;
        if (!m_committed) {
            for (auto it = m_entries.rbegin(); it != m_entries.rend(); ++it) {
                try {
                    const Entry& entry = it->second;
                    if (entry.existed) {
                        std::filesystem::create_directories(entry.target.parent_path());
                        std::filesystem::copy_file(entry.backup, entry.target,
                                                   std::filesystem::copy_options::overwrite_existing);
                    } else {
                        std::filesystem::remove(entry.target);
                    }
                } catch (const std::exception& error) {
                    restored = false;
                    report(std::string("Profile rollback failed: ") + error.what() +
                           "; backups: " + m_backup_root.u8string());
                }
            }
        }
        if (restored) {
            std::error_code error;
            std::filesystem::remove_all(m_backup_root, error);
            if (error) report("Cannot remove profile backups: " + error.message());
        }
    }
    void track(const Path& target)
    {
        const auto key = target.lexically_normal().u8string();
        if (m_entries.count(key)) return;
        Entry entry {target, {}, std::filesystem::exists(target)};
        if (entry.existed) {
            entry.backup = m_backup_root / std::to_string(m_entries.size());
            std::filesystem::copy_file(target, entry.backup);
        }
        m_entries.emplace(key, std::move(entry));
    }
    void commit() noexcept { m_committed = true; }

private:
    struct Entry { Path target, backup; bool existed; };
    void report(const std::string& message) noexcept
    {
        try { if (m_report) m_report(message); } catch (...) {}
    }
    Path m_backup_root;
    Reporter m_report;
    std::map<std::string, Entry> m_entries;
    bool m_committed = false;
};
} // namespace Slic3r::GUI
