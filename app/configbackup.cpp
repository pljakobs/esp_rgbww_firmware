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
 * Snapshot/restore for the persistent ConfigDB stores.
 *
 * Layout on lfs1:
 *
 *   /backups/<8-digit-id>/version.json   schema/firmware stamp sidecar
 *   /backups/<8-digit-id>/complete       marker written only after a healthy boot
 *   /backups/<8-digit-id>/app-config/    raw ConfigDB store files
 *   /backups/<8-digit-id>/app-data/      raw ConfigDB store files
 *   /backups/restore.json                pending restore request (consumed on boot)
 *
 * The newest ten committed snapshots are kept. A snapshot taken at boot is
 * only committed by Application::markFirmwareHealthy(), so a boot that crashes
 * or loops never enters the history. Snapshots are taken before ConfigDB is
 * loaded, which makes them the rollback point for schema migrations.
 *
 * lfs0 remains the active file system. lfs1 is mounted as a separate
 * IFS::FileSystem instance and IFS::FileCopier copies between the two.
 */

#include <RGBWWCtrl.h>
#include <configbackup.h>
#include <LittleFS.h>
#include <IFS/FileCopier.h>
#include <IFS/Directory.h>
#include <IFS/TimeStamp.h>
#include <Storage.h>
#include <FlashString/Stream.hpp>
#include <algorithm>
#include <cstdio>

namespace
{
constexpr const char* BACKUP_ROOT = "/backups";
constexpr const char* RESTORE_MARKER = "/backups/restore.json";
constexpr unsigned MAX_BACKUPS = 10;

IMPORT_FSTR_LOCAL(api_version_json, PROJECT_DIR "/api-version.json");

struct SchemaStamp {
	String apiVersion;
	String schemaHash;
};

const SchemaStamp& schemaStamp()
{
	static SchemaStamp stamp;
	static bool loaded = false;
	if(!loaded) {
		loaded = true;
		/*
		 * Only the two top-level stamps are needed. Filtering avoids
		 * allocating the sourceSchemas/artifacts arrays, which would otherwise
		 * exceed a small JSON document (and quietly leave the stamp empty).
		 */
		DynamicJsonDocument filter(256);
		filter[F("apiVersion")] = true;
		filter[F("schemaHash")] = true;

		DynamicJsonDocument doc(512);
		FSTR::Stream stream(api_version_json);
		const auto error = deserializeJson(doc, stream, DeserializationOption::Filter(filter));
		if(!error) {
			stamp.apiVersion = doc[F("apiVersion")].as<String>();
			stamp.schemaHash = doc[F("schemaHash")].as<String>();
		}
		if(stamp.schemaHash.length() == 0) {
			cdebug_w(APPLICATION, "ConfigBackup: " ANSI_COLOR_YELLOW "cannot read schema stamp from api-version.json" ANSI_COLOR_RESET);
		}
	}
	return stamp;
}

void addSchemaStamp(JsonObject& target)
{
	const auto& stamp = schemaStamp();
	if(stamp.apiVersion.length() != 0) {
		target[F("apiVersion")] = stamp.apiVersion;
	}
	if(stamp.schemaHash.length() != 0) {
		target[F("schemaHash")] = stamp.schemaHash;
	}
}

bool isSnapshotId(const String& id)
{
	if(id.length() < 8 || id.length() > 10) {
		return false;
	}
	for(unsigned i = 0; i < id.length(); ++i) {
		const char c = id[i];
		if(c < '0' || c > '9') {
			return false;
		}
	}
	return true;
}

uint32_t snapshotNumber(const String& id)
{
	uint32_t value = 0;
	for(unsigned i = 0; i < id.length(); ++i) {
		value = value * 10u + uint32_t(id[i] - '0');
	}
	return value;
}

String snapshotPath(const String& id)
{
	return String(BACKUP_ROOT) + "/" + id;
}

bool fileExists(IFS::FileSystem& fs, const String& path)
{
	IFS::Stat stat;
	return fs.stat(path, &stat) >= 0 && !stat.isDir();
}

bool dirExists(IFS::FileSystem& fs, const String& path)
{
	IFS::Stat stat;
	return fs.stat(path, &stat) >= 0 && stat.isDir();
}

/*
 * IFS::FileSystem::makedirs() skips over absolute paths because its loop only
 * considers separators at index > 0. Create each level explicitly instead.
 */
bool ensureDir(IFS::FileSystem& fs, const String& path)
{
	if(path.length() == 0) {
		return false;
	}

	for(unsigned start = (path[0] == '/') ? 1 : 0;;) {
		const int slash = path.indexOf('/', start);
		const String level = (slash < 0) ? path : path.substring(0, slash);
		if(level.length() != 0) {
			const int error = fs.mkdir(level);
			if(error < 0 && error != IFS::Error::Exists) {
				return false;
			}
		}
		if(slash < 0) {
			break;
		}
		start = unsigned(slash) + 1;
	}
	return true;
}

bool writeFileText(IFS::FileSystem& fs, const String& path, const String& content)
{
	IFS::File file(&fs);
	if(!file.open(path, IFS::File::CreateNewAlways | IFS::File::WriteOnly)) {
		return false;
	}
	const bool ok = file.write(content) && file.getLastError() >= 0;
	file.close();
	return ok;
}

bool writeFileAtomic(IFS::FileSystem& fs, const String& path, const String& content)
{
	const String tempPath = path + F(".tmp");
	if(!writeFileText(fs, tempPath, content)) {
		return false;
	}
	fs.remove(path);
	if(fs.rename(tempPath, path) < 0) {
		fs.remove(tempPath);
		return false;
	}
	return true;
}

String readFileText(IFS::FileSystem& fs, const String& path)
{
	IFS::File file(&fs);
	if(!file.open(path, IFS::File::ReadOnly)) {
		return String();
	}
	String content;
	file.readContent([&](const char* buffer, size_t size) -> int {
		content.concat(buffer, size);
		return int(size);
	});
	file.close();
	return content;
}

bool readSnapshotEntry(IFS::FileSystem& fs, const String& id, ConfigBackup::Entry& entry)
{
	entry = ConfigBackup::Entry();
	entry.id = id;
	const String text = readFileText(fs, snapshotPath(id) + F("/version.json"));
	if(text.length() == 0) {
		return true;
	}
	DynamicJsonDocument doc(1024);
	if(deserializeJson(doc, text)) {
		return true;
	}
	entry.fw = doc[F("fw")].as<String>();
	entry.apiVersion = doc[F("apiVersion")].as<String>();
	entry.schemaHash = doc[F("schemaHash")].as<String>();
	entry.created = doc[F("created")] | 0u;
	return true;
}

bool isCompatibleWithFirmware(const ConfigBackup::Entry& entry)
{
	const auto& stamp = schemaStamp();
	if(entry.schemaHash.length() == 0 || stamp.schemaHash.length() == 0) {
		return false;
	}
	return entry.schemaHash == stamp.schemaHash;
}

bool collectSnapshots(IFS::FileSystem& fs, bool completeOnly, std::vector<String>& ids)
{
	ids.clear();
	if(!dirExists(fs, BACKUP_ROOT)) {
		return true;
	}
	IFS::Directory dir(&fs);
	if(!dir.open(BACKUP_ROOT)) {
		return false;
	}
	while(dir.next()) {
		const auto& stat = dir.stat();
		if(!stat.isDir()) {
			continue;
		}
		const String id = stat.name.c_str();
		if(!isSnapshotId(id)) {
			continue;
		}
		if(completeOnly && !fileExists(fs, snapshotPath(id) + F("/complete"))) {
			continue;
		}
		ids.push_back(id);
	}
	std::sort(ids.begin(), ids.end(), [](const String& a, const String& b) {
		return snapshotNumber(a) < snapshotNumber(b);
	});
	return true;
}

} // namespace

ConfigBackup configBackup;

bool ConfigBackup::mount()
{
	if(backupFs) {
		return true;
	}

	const auto partition = Storage::findPartition(F("lfs1"));
	if(!partition) {
		return false;
	}

	auto* active = IFS::getDefaultFileSystem();
	if(active == nullptr) {
		return false;
	}
	IFS::FileSystem::Info activeInfo;
	if(active->getinfo(activeInfo) >= 0 && activeInfo.partition == partition) {
		// lfs1 is currently the active fallback file system; using it for
		// snapshots would copy the store onto itself.
		cdebug_w(APPLICATION, "ConfigBackup: " ANSI_COLOR_YELLOW "lfs1 is the active file system, backup disabled" ANSI_COLOR_RESET);
		return false;
	}

	std::unique_ptr<IFS::FileSystem> fs{IFS::createLfsFilesystem(partition)};
	if(!fs) {
		cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "cannot create lfs1 file system" ANSI_COLOR_RESET);
		return false;
	}
	if(fs->mount() < 0) {
		cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "cannot mount lfs1" ANSI_COLOR_RESET);
		return false;
	}

	backupFs = std::move(fs);
	return true;
}

void ConfigBackup::unmount()
{
	backupFs.reset();
}

bool ConfigBackup::isAvailable()
{
	return mount();
}

size_t ConfigBackup::treeSize(IFS::FileSystem& fs, const String& path)
{
	IFS::Directory dir(&fs);
	if(!dir.open(path)) {
		return 0;
	}
	size_t total = 0;
	while(dir.next()) {
		const auto& stat = dir.stat();
		if(stat.isDir()) {
			total += treeSize(fs, path + "/" + stat.name.c_str());
		} else {
			total += size_t(stat.size);
		}
	}
	return total;
}

String ConfigBackup::nextId()
{
	std::vector<String> ids;
	uint32_t maxId = 0;
	if(collectSnapshots(*backupFs, false, ids)) {
		for(const auto& id : ids) {
			maxId = std::max(maxId, snapshotNumber(id));
		}
	}
	char buffer[12];
	std::snprintf(buffer, sizeof(buffer), "%08u", unsigned(maxId + 1));
	return String(buffer);
}

bool ConfigBackup::removeTree(IFS::FileSystem& fs, const String& path)
{
	IFS::Directory dir(&fs);
	if(!dir.open(path)) {
		const int error = dir.getLastError();
		return error == IFS::Error::NotFound;
	}

	std::vector<String> files;
	std::vector<String> dirs;
	while(dir.next()) {
		const auto& stat = dir.stat();
		const String name = stat.name.c_str();
		if(stat.isDir()) {
			dirs.push_back(name);
		} else {
			files.push_back(name);
		}
	}
	dir.close();

	for(const auto& name : files) {
		const int error = fs.remove(path + "/" + name);
		if(error < 0 && error != IFS::Error::NotFound) {
			return false;
		}
	}
	for(const auto& name : dirs) {
		if(!removeTree(fs, path + "/" + name)) {
			return false;
		}
	}
	const int error = fs.remove(path);
	return error >= 0 || error == IFS::Error::NotFound;
}

bool ConfigBackup::clearDir(IFS::FileSystem& fs, const String& path)
{
	IFS::Directory dir(&fs);
	if(!dir.open(path)) {
		const int error = dir.getLastError();
		return error == IFS::Error::NotFound;
	}

	std::vector<String> files;
	std::vector<String> dirs;
	while(dir.next()) {
		const auto& stat = dir.stat();
		const String name = stat.name.c_str();
		if(stat.isDir()) {
			dirs.push_back(name);
		} else {
			files.push_back(name);
		}
	}
	dir.close();

	for(const auto& name : files) {
		const int error = fs.remove(path + "/" + name);
		if(error < 0 && error != IFS::Error::NotFound) {
			return false;
		}
	}
	for(const auto& name : dirs) {
		if(!removeTree(fs, path + "/" + name)) {
			return false;
		}
	}
	return true;
}

bool ConfigBackup::copyTree(IFS::FileSystem& src, const String& srcPath, IFS::FileSystem& dst, const String& dstPath)
{
	if(!ensureDir(dst, dstPath)) {
		cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "cannot create %s on backup partition" ANSI_COLOR_RESET,
				 dstPath.c_str());
		return false;
	}

	IFS::FileCopier copier(src, dst);
	copier.onError([](const IFS::FileCopier::ErrorInfo& info) -> bool {
		cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "copy failed: %s" ANSI_COLOR_RESET, String(info).c_str());
		return false;
	});
	return copier.copyDir(srcPath, dstPath);
}

bool ConfigBackup::prunePending()
{
	std::vector<String> ids;
	if(!collectSnapshots(*backupFs, false, ids)) {
		return false;
	}
	bool ok = true;
	for(const auto& id : ids) {
		if(!fileExists(*backupFs, snapshotPath(id) + F("/complete"))) {
			ok = removeTree(*backupFs, snapshotPath(id)) && ok;
		}
	}
	return ok;
}

bool ConfigBackup::pruneComplete(unsigned keep)
{
	std::vector<String> ids;
	if(!collectSnapshots(*backupFs, true, ids)) {
		return false;
	}
	bool ok = true;
	while(ids.size() > keep) {
		ok = removeTree(*backupFs, snapshotPath(ids.front())) && ok;
		ids.erase(ids.begin());
	}
	return ok;
}

String ConfigBackup::createSnapshot(const char* reason)
{
	if(!mount()) {
		return String();
	}
	auto* active = IFS::getDefaultFileSystem();
	if(active == nullptr) {
		return String();
	}

	prunePending();

	const char* databases[] = {configDB_PATH, dataDB_PATH};
	size_t sourceSize = 0;
	for(const char* database : databases) {
		if(dirExists(*active, database)) {
			sourceSize += treeSize(*active, database);
		}
	}
	if(sourceSize == 0) {
		return String();
	}

	const size_t needed = sourceSize + 4096;
	IFS::FileSystem::Info info;
	if(backupFs->getinfo(info) < 0) {
		return String();
	}

	/*
	 * Make room for the new snapshot, but only after verifying that deleting
	 * old snapshots will actually be enough. Otherwise a snapshot that can
	 * never fit would wipe the entire history for nothing.
	 */
	std::vector<String> complete;
	if(!collectSnapshots(*backupFs, true, complete)) {
		return String();
	}
	size_t available = info.freeSpace;
	size_t removeCount = 0;
	while(available < needed && removeCount < complete.size()) {
		available += treeSize(*backupFs, snapshotPath(complete[removeCount]));
		++removeCount;
	}
	if(available < needed) {
		cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "not enough space for snapshot (%u required, %u available even after pruning)" ANSI_COLOR_RESET,
				 unsigned(needed), unsigned(available));
		return String();
	}
	for(size_t i = 0; i < removeCount; ++i) {
		if(!removeTree(*backupFs, snapshotPath(complete[i]))) {
			return String();
		}
	}

	const String id = nextId();
	const String root = snapshotPath(id);
	if(!ensureDir(*backupFs, root)) {
		return String();
	}

	bool copied = false;
	for(const char* database : databases) {
		if(!dirExists(*active, database)) {
			continue;
		}
		if(!copyTree(*active, database, *backupFs, root + "/" + database)) {
			removeTree(*backupFs, root);
			return String();
		}
		copied = true;
	}
	if(!copied) {
		removeTree(*backupFs, root);
		return String();
	}

	DynamicJsonDocument doc(1024);
	doc[F("id")] = id;
	doc[F("fw")] = fw_git_version;
	doc[F("reason")] = reason;
	const time_t now = IFS::fsGetTimeUTC();
	doc[F("created")] = (now > 1600000000) ? uint32_t(now) : 0u;
	auto object = doc.as<JsonObject>();
	addSchemaStamp(object);

	String json;
	serializeJson(doc, json);
	if(!writeFileAtomic(*backupFs, root + F("/version.json"), json)) {
		removeTree(*backupFs, root);
		return String();
	}

	cdebug_i(APPLICATION, "ConfigBackup: " ANSI_COLOR_BLUE "snapshot %s created (%s, %u bytes)" ANSI_COLOR_RESET,
			 id.c_str(), reason, unsigned(sourceSize));
	return id;
}

bool ConfigBackup::commitSnapshot(const String& id)
{
	if(!backupFs) {
		return false;
	}
	const String root = snapshotPath(id);
	if(!dirExists(*backupFs, root)) {
		return false;
	}
	return writeFileAtomic(*backupFs, root + F("/complete"), F("ok"));
}

void ConfigBackup::beginBoot()
{
	if(!mount()) {
		return;
	}

	const String marker = fileExists(*backupFs, RESTORE_MARKER) ? readFileText(*backupFs, RESTORE_MARKER) : String();
	bool restored = false;
	if(marker.length() != 0) {
		DynamicJsonDocument doc(512);
		bool handled = true;
		String id;
		bool force = false;
		if(!deserializeJson(doc, marker)) {
			id = doc[F("id")].as<String>();
			force = doc[F("force")] | false;
		}

		if(!isSnapshotId(id) || !fileExists(*backupFs, snapshotPath(id) + F("/complete"))) {
			cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "restore request references an unknown snapshot" ANSI_COLOR_RESET);
		} else {
			ConfigBackup::Entry entry;
			readSnapshotEntry(*backupFs, id, entry);
			if(!force && !isCompatibleWithFirmware(entry)) {
				cdebug_w(APPLICATION, "ConfigBackup: " ANSI_COLOR_YELLOW "restore of %s refused: firmware/schema mismatch (backup %s / %s, current %s / %s)" ANSI_COLOR_RESET,
						 id.c_str(), entry.fw.c_str(), entry.schemaHash.c_str(), fw_git_version,
						 schemaStamp().schemaHash.c_str());
			} else {
				// Never overwrite the active stores without a safety copy of them.
				const String rescue = createSnapshot("pre-restore");
				if(rescue.length() == 0) {
					cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "restore of %s deferred: cannot create pre-restore snapshot" ANSI_COLOR_RESET,
							 id.c_str());
					return;
				}
				if(!commitSnapshot(rescue)) {
					cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "restore of %s deferred: cannot commit pre-restore snapshot" ANSI_COLOR_RESET,
							 id.c_str());
					return;
				}

				bool applied = false;
				if(!applyRestore(id, rescue, applied)) {
					handled = false;
					cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "restore of %s failed; keeping request for next boot" ANSI_COLOR_RESET,
							 id.c_str());
				} else if(applied) {
					restored = true;
					cdebug_i(APPLICATION, "ConfigBackup: " ANSI_COLOR_GREEN "restored snapshot %s" ANSI_COLOR_RESET, id.c_str());
				} else {
					cdebug_w(APPLICATION, "ConfigBackup: " ANSI_COLOR_YELLOW "restore of %s failed; previous configuration rolled back" ANSI_COLOR_RESET,
							 id.c_str());
				}
			}
		}

		if(handled) {
			backupFs->remove(RESTORE_MARKER);
		} else {
			return;
		}
	}

	/*
	 * After a restore the active stores already match an existing committed
	 * snapshot. Skip the "boot" snapshot for this boot so its old contents are
	 * not re-stamped with the current schema generation. The next boot will
	 * snapshot the migrated/loaded state with the correct stamp.
	 */
	if(!restored) {
		pendingId = createSnapshot("boot");
	}
}

void ConfigBackup::commitBoot()
{
	if(!backupFs || pendingId.length() == 0) {
		return;
	}
	if(commitSnapshot(pendingId)) {
		cdebug_i(APPLICATION, "ConfigBackup: " ANSI_COLOR_GREEN "snapshot %s committed" ANSI_COLOR_RESET, pendingId.c_str());
		pruneComplete(MAX_BACKUPS);
	} else {
		cdebug_e(APPLICATION, "ConfigBackup: " ANSI_COLOR_RED "cannot commit snapshot %s" ANSI_COLOR_RESET, pendingId.c_str());
	}
	pendingId = String();
}

bool ConfigBackup::applyRestore(const String& id, const String& rescueId, bool& applied)
{
	applied = false;
	auto* active = IFS::getDefaultFileSystem();
	if(active == nullptr || !backupFs) {
		return false;
	}

	const char* databases[] = {configDB_PATH, dataDB_PATH};
	bool hasData = false;
	for(const char* database : databases) {
		hasData = hasData || dirExists(*backupFs, snapshotPath(id) + "/" + database);
	}
	if(!hasData) {
		return false;
	}

	auto rollback = [&]() -> bool {
		if(rescueId.length() == 0) {
			return false;
		}
		for(const char* database : databases) {
			if(!clearDir(*active, database)) {
				return false;
			}
			const String source = snapshotPath(rescueId) + "/" + database;
			if(dirExists(*backupFs, source) && !copyTree(*backupFs, source, *active, database)) {
				return false;
			}
		}
		return true;
	};

	for(const char* database : databases) {
		if(!clearDir(*active, database)) {
			// Nothing has been copied for this database yet, but earlier ones
			// may already have been replaced.
			return rollback();
		}
		const String source = snapshotPath(id) + "/" + database;
		if(!dirExists(*backupFs, source)) {
			continue;
		}
		if(!copyTree(*backupFs, source, *active, database)) {
			return rollback();
		}
	}
	applied = true;
	return true;
}

bool ConfigBackup::list(std::vector<Entry>& entries)
{
	entries.clear();
	if(!mount()) {
		return false;
	}

	std::vector<String> ids;
	if(!collectSnapshots(*backupFs, true, ids)) {
		return false;
	}
	for(auto it = ids.rbegin(); it != ids.rend() && entries.size() < MAX_BACKUPS; ++it) {
		Entry entry;
		readSnapshotEntry(*backupFs, *it, entry);
		entry.compatible = isCompatibleWithFirmware(entry);
		entries.push_back(entry);
	}
	return true;
}

bool ConfigBackup::requestRestore(const String& id, bool force, String& error)
{
	if(!mount()) {
		error = F("backup partition unavailable");
		return false;
	}
	if(!isSnapshotId(id) || !fileExists(*backupFs, snapshotPath(id) + F("/complete"))) {
		error = F("unknown backup");
		return false;
	}

	ConfigBackup::Entry entry;
	readSnapshotEntry(*backupFs, id, entry);
	if(!force && !isCompatibleWithFirmware(entry)) {
		error = F("backup was written by a different firmware/schema; set force=true to restore anyway");
		return false;
	}

	DynamicJsonDocument doc(256);
	doc[F("id")] = id;
	doc[F("force")] = force;
	String json;
	serializeJson(doc, json);
	if(!writeFileAtomic(*backupFs, RESTORE_MARKER, json)) {
		error = F("cannot write restore marker");
		return false;
	}
	return true;
}
