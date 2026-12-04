/**
 * @file
 * @author  Peter Jakobs http://github.com/pljakobs
 *
 * @section LICENSE
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 3
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details at
 * https://www.gnu.org/copyleft/gpl.html
 *
 * @section DESCRIPTION
 *
 * Boot-time snapshots of the persistent ConfigDB stores on the second
 * LittleFS partition (lfs1).
 *
 * lfs0 is the active file system. The backup partition is mounted as a
 * separate IFS::FileSystem instance so IFS::FileCopier can copy between the
 * two partitions without disturbing the active file system.
 */

#pragma once

#include <IFS/FileSystem.h>
#include <vector>
#include <memory>

class ConfigBackup
{
public:
	struct Entry {
		String id;
		String fw;
		String apiVersion;
		String schemaHash;
		uint32_t created{0};
		bool compatible{false};
	};

	/**
	 * @brief Take a pre-migration snapshot for this boot.
	 *
	 * Applies a pending restore request first, then snapshots the current
	 * app-config/app-data directories as an uncommitted ("pending") backup.
	 * Call before ConfigDB is opened and before any file-level migration runs.
	 */
	void beginBoot();

	/**
	 * @brief Commit the snapshot taken by beginBoot().
	 *
	 * Called once the firmware has proved stable. Only committed snapshots
	 * count towards the "last N successful reboots" ring.
	 */
	void commitBoot();

	/**
	 * @brief List committed snapshots, newest first.
	 * @retval false if the backup partition is unavailable.
	 */
	bool list(std::vector<Entry>& entries);

	/**
	 * @brief Queue a snapshot for restore on the next boot.
	 * @param id Snapshot id as returned by list()
	 * @param force Allow restoring a snapshot from another firmware/schema
	 * @param error Receives a human-readable failure reason
	 */
	bool requestRestore(const String& id, bool force, String& error);

	/** @brief True when the backup partition is present and distinct from the active one. */
	bool isAvailable();

private:
	std::unique_ptr<IFS::FileSystem> backupFs;
	String pendingId;

	bool mount();
	void unmount();

	String createSnapshot(const char* reason);
	bool commitSnapshot(const String& id);
	/**
	 * @param applied Set true when the snapshot contents were copied in; false
	 * when the restore failed but the pre-restore state was successfully
	 * rolled back.
	 * @retval true when the active stores are consistent (restored or rolled
	 * back), false when they may be damaged.
	 */
	bool applyRestore(const String& id, const String& rescueId, bool& applied);

	bool prunePending();
	bool pruneComplete(unsigned keep);
	bool removeTree(IFS::FileSystem& fs, const String& path);
	bool clearDir(IFS::FileSystem& fs, const String& path);
	bool copyTree(IFS::FileSystem& src, const String& srcPath, IFS::FileSystem& dst, const String& dstPath);

	size_t treeSize(IFS::FileSystem& fs, const String& path);
	String nextId();
};

extern ConfigBackup configBackup;
