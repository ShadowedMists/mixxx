#include "library/rekordbox/rekordboxfeature.h"

#include <mp3guessenc.h>
#include <rekordbox_anlz.h>
#include <rekordbox_pdb.h>

#include <QAbstractItemView>
#include <QApplication>
#include <QDir>
#include <QFileDialog>
#include <QMap>
#include <QMenu>
#include <QInputDialog>
#include <QLineEdit>
#include <QPersistentModelIndex>
#include <QMessageBox>
#include <QSettings>
#include <QScopeGuard>
#include <QTimer>
#include <QString>
#include <QStringList>
#include <QTextCodec>
#include <QtDebug>
#include <algorithm>
#include <cstdint>

#include "engine/engine.h"
#include "library/dao/trackschema.h"
#include "library/library.h"
#include "library/queryutil.h"
#include "library/rekordbox/commentlab.h"
#include "library/rekordbox/timing.h"
#ifdef MIXXX_REKORDBOX_ONELIBRARY
#include "library/rekordbox/onelibrary.h"
#endif
#include "library/starrating.h"
#include "library/rekordbox/exportpaths.h"
#include "library/rekordbox/rekordboxconstants.h"
#include "library/trackcollection.h"
#include "library/trackcollectionmanager.h"
#include "library/treeitem.h"
#include "moc_rekordboxfeature.cpp"
#include "track/beats.h"
#include "track/cue.h"
#include "track/keyfactory.h"
#include "track/keyutils.h"
#include "track/track.h"
#include "util/color/color.h"
#include "util/db/dbconnectionpooled.h"
#include "util/db/dbconnectionpooler.h"
#include "util/sandbox.h"
#include "waveform/waveform.h"
#include "widget/wlibrary.h"
#include "widget/wlibrarytextbrowser.h"

#define IS_RECORDBOX_DEVICE "::isRecordboxDevice::"
#define IS_NOT_RECORDBOX_DEVICE "::isNotRecordboxDevice::"

namespace {

const QString kRekordboxLibraryTable = QStringLiteral("rekordbox_library");
const QString kRekordboxPlaylistsTable = QStringLiteral("rekordbox_playlists");
const QString kRekordboxPlaylistTracksTable = QStringLiteral("rekordbox_playlist_tracks");

const QString kPLaylistPathDelimiter = QStringLiteral("-->");

QString findRekordboxDatabasePath(const QString& devicePath) {
    const auto paths = mixxx::rekordbox::findExportPaths(QDir(devicePath));
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (!paths.oneLibrary.isEmpty()) {
        return paths.oneLibrary;
    }
#endif
    if (!paths.oneLibrary.isEmpty()) {
        qDebug() << "Rekordbox OneLibrary export detected on" << devicePath
                 << (paths.legacy.isEmpty() ? "without a supported export.pdb"
                                            : "using legacy export.pdb");
    }
    return paths.legacy;
}

enum class IDForColor : uint8_t {
    Pink = 1,
    Red,
    Orange,
    Yellow,
    Green,
    Aqua,
    Blue,
    Purple
};

constexpr mixxx::RgbColor kColorForIDPink(0xF870F8);
constexpr mixxx::RgbColor kColorForIDRed(0xF80000);
constexpr mixxx::RgbColor kColorForIDOrange(0xF8A030);
constexpr mixxx::RgbColor kColorForIDYellow(0xF8E331);
constexpr mixxx::RgbColor kColorForIDGreen(0x1EE000);
constexpr mixxx::RgbColor kColorForIDAqua(0x16C0F8);
constexpr mixxx::RgbColor kColorForIDBlue(0x0150F8);
constexpr mixxx::RgbColor kColorForIDPurple(0x9808F8);
constexpr mixxx::RgbColor kColorForIDNoColor(0x0);

struct memory_cue_loop_t {
    mixxx::audio::FramePos startPosition;
    mixxx::audio::FramePos endPosition;
    QString comment;
    mixxx::RgbColor::optional_t color;
};

bool createLibraryTable(QSqlDatabase& database, const QString& tableName) {
    qDebug() << "Creating Rekordbox library table: " << tableName;

    QSqlQuery query(database);
    query.prepare(
            "CREATE TABLE IF NOT EXISTS " + tableName +
            " ("
            "    id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "    rb_id INTEGER,"
            "    pdb_path TEXT,"
            "    artist TEXT,"
            "    title TEXT,"
            "    album TEXT,"
            "    year INTEGER,"
            "    genre TEXT,"
            "    tracknumber TEXT,"
            "    location TEXT UNIQUE,"
            "    comment TEXT,"
            "    duration INTEGER,"
            "    bitrate TEXT,"
            "    bpm FLOAT,"
            "    key TEXT,"
            "    key_id INTEGER,"
            "    rating INTEGER,"
            "    analyze_path TEXT UNIQUE,"
            "    device TEXT,"
            "    color INTEGER"
            ");");

    if (!query.exec()) {
        LOG_FAILED_QUERY(query);
        return false;
    }

    return true;
}

bool createPlaylistsTable(QSqlDatabase& database, const QString& tableName) {
    qDebug() << "Creating Rekordbox playlists table: " << tableName;

    QSqlQuery query(database);
    query.prepare(
            "CREATE TABLE IF NOT EXISTS " + tableName +
            " ("
            "    id INTEGER PRIMARY KEY,"
            "    name TEXT UNIQUE"
            ");");

    if (!query.exec()) {
        LOG_FAILED_QUERY(query);
        return false;
    }

    return true;
}

bool createPlaylistTracksTable(QSqlDatabase& database, const QString& tableName) {
    qDebug() << "Creating Rekordbox playlist tracks table: " << tableName;

    QSqlQuery query(database);
    query.prepare(
            "CREATE TABLE IF NOT EXISTS " + tableName +
            " ("
            "    id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "    playlist_id INTEGER REFERENCES rekordbox_playlists(id),"
            "    track_id INTEGER REFERENCES rekordbox_library(id),"
            "    position INTEGER"
            ");");

    if (!query.exec()) {
        LOG_FAILED_QUERY(query);
        return false;
    }

    return true;
}

bool dropTable(QSqlDatabase& database, const QString& tableName) {
    qDebug() << "Dropping Rekordbox table: " << tableName;

    QSqlQuery query(database);
    query.prepare("DROP TABLE IF EXISTS " + tableName);

    if (!query.exec()) {
        LOG_FAILED_QUERY(query);
        return false;
    }

    return true;
}

// This function is executed in a separate thread other than the main thread
// The returned list owns the pointers, but we can't use a unique_ptr because
// the result is passed by a const reference inside QFuture and than copied
// to the main thread requiring a copy-able object.
QList<TreeItem*> findRekordboxDevices() {
    QThread* thisThread = QThread::currentThread();
    thisThread->setPriority(QThread::LowPriority);

    QList<TreeItem*> foundDevices;

#if defined(__WINDOWS__)
    // Repopulate drive list
    QFileInfoList drives = QDir::drives();
    // show drive letters
    foreach (QFileInfo drive, drives) {
        // Using drive.filePath() instead of drive.canonicalPath() as it
        // freezes interface too much if there is a network share mounted
        // (drive letter assigned) but unavailable
        //
        // drive.canonicalPath() make a system call to the underlying filesystem
        // introducing delay if it is unreadable.
        // drive.filePath() doesn't make any access to the filesystem and consequently
        // shorten the delay

        if (!findRekordboxDatabasePath(drive.filePath()).isEmpty()) {
            QString displayPath = drive.filePath();
            if (displayPath.endsWith("/")) {
                displayPath.chop(1);
            }
            QList<QString> data;
            data << drive.filePath();
            data << IS_RECORDBOX_DEVICE;
            auto* pFoundDevice = new TreeItem(
                    std::move(displayPath),
                    QVariant(data));
            foundDevices << pFoundDevice;
        }
    }
#elif defined(__LINUX__)
    // To get devices on Linux, we look for directories under /media and
    // /run/media/$USER.
    QFileInfoList devices;

    // Add folders under /media to devices.
    devices += QDir(QStringLiteral("/media")).entryInfoList(QDir::AllDirs | QDir::NoDotAndDotDot);

    // Add folders under /media/$USER to devices.
    QDir mediaUserDir(QStringLiteral("/media/") + QString::fromLocal8Bit(qgetenv("USER")));
    devices += mediaUserDir.entryInfoList(
            QDir::AllDirs | QDir::NoDotAndDotDot);

    // Add folders under /run/media/$USER to devices.
    QDir runMediaUserDir(QStringLiteral("/run/media/") + QString::fromLocal8Bit(qgetenv("USER")));
    devices += runMediaUserDir.entryInfoList(
            QDir::AllDirs | QDir::NoDotAndDotDot);

    foreach (QFileInfo device, devices) {
        if (!findRekordboxDatabasePath(device.filePath()).isEmpty()) {
            auto* pFoundDevice = new TreeItem(
                    device.fileName(),
                    QVariant(QList<QString>{device.filePath(), IS_RECORDBOX_DEVICE}));
            foundDevices << pFoundDevice;
        }
    }
#else // __APPLE__
    QFileInfoList devices = QDir(QStringLiteral("/Volumes")).entryInfoList(QDir::AllDirs | QDir::NoDotAndDotDot);

    foreach (QFileInfo device, devices) {
        if (!findRekordboxDatabasePath(device.filePath()).isEmpty()) {
            QList<QString> data;
            data << device.filePath();
            data << IS_RECORDBOX_DEVICE;
            auto* pFoundDevice = new TreeItem(
                    device.fileName(),
                    QVariant(data));
            foundDevices << pFoundDevice;
        }
    }
#endif

    return foundDevices;
}

template<typename Base, typename T>
inline bool instanceof (const T* ptr) {
    return dynamic_cast<const Base*>(ptr) != nullptr;
}

QString fromUtf16LeString(const std::string& toConvert) {
    // Kaitai uses std::string as single container for all string encodings.
    return QTextCodec::codecForName("UTF-16LE")
            ->toUnicode(toConvert.data(), static_cast<int>(toConvert.length()));
}

QString fromUtf16BeString(const std::string& toConvert) {
    // Kaitai uses std::string as single container for all string encodings.
    int length = static_cast<int>(toConvert.length()) - 2; // strip off trailing nullbyte
    return QTextCodec::codecForName("UTF-16BE")->toUnicode(toConvert.data(), length);
}

// Functions getText and parseDeviceDB are roughly based on the following Java file:
// https://github.com/Deep-Symmetry/crate-digger/commit/f09fa9fc097a2a428c43245ddd542ac1370c1adc
// getText is needed because the strings in the PDB file "have a variety of obscure representations".

QString getText(rekordbox_pdb_t::device_sql_string_t* deviceString) {
    QString text;

    if (instanceof <rekordbox_pdb_t::device_sql_short_ascii_t>(deviceString->body())) {
        rekordbox_pdb_t::device_sql_short_ascii_t* shortAsciiString =
                static_cast<rekordbox_pdb_t::device_sql_short_ascii_t*>(deviceString->body());
        text = QString::fromStdString(shortAsciiString->text());
    } else if (instanceof <rekordbox_pdb_t::device_sql_long_ascii_t>(deviceString->body())) {
        rekordbox_pdb_t::device_sql_long_ascii_t* longAsciiString =
                static_cast<rekordbox_pdb_t::device_sql_long_ascii_t*>(deviceString->body());
        text = QString::fromStdString(longAsciiString->text());
    } else if (instanceof <rekordbox_pdb_t::device_sql_long_utf16le_t>(deviceString->body())) {
        rekordbox_pdb_t::device_sql_long_utf16le_t* longUtf16leString =
                static_cast<rekordbox_pdb_t::device_sql_long_utf16le_t*>(deviceString->body());
        text = fromUtf16LeString(longUtf16leString->text());
    }

    // Some strings read from Rekordbox *.PDB files contain random null characters
    // which if not removed cause Mixxx to crash when attempting to read file paths
    return text.remove(QChar('\x0'));
}

int createDevicePlaylist(QSqlDatabase& database, const QString& devicePath) {
    int playlistID = kInvalidPlaylistId;

    QSqlQuery queryInsertIntoDevicePlaylist(database);
    queryInsertIntoDevicePlaylist.prepare(
            "INSERT INTO " + kRekordboxPlaylistsTable +
            " (name) "
            "VALUES (:name)");

    queryInsertIntoDevicePlaylist.bindValue(":name", devicePath);

    if (!queryInsertIntoDevicePlaylist.exec()) {
        LOG_FAILED_QUERY(queryInsertIntoDevicePlaylist)
                << "devicePath: " << devicePath;
        return playlistID;
    }

    QSqlQuery idQuery(database);
    idQuery.prepare("select id from " + kRekordboxPlaylistsTable + " where name=:path");
    idQuery.bindValue(":path", devicePath);

    if (!idQuery.exec()) {
        LOG_FAILED_QUERY(idQuery)
                << "devicePath: " << devicePath;
        return playlistID;
    }

    while (idQuery.next()) {
        playlistID = idQuery.value(idQuery.record().indexOf("id")).toInt();
    }

    return playlistID;
}

mixxx::RgbColor colorFromID(int colorID) {
    switch (static_cast<IDForColor>(colorID)) {
    case IDForColor::Pink:
        return kColorForIDPink;
    case IDForColor::Red:
        return kColorForIDRed;
    case IDForColor::Orange:
        return kColorForIDOrange;
    case IDForColor::Yellow:
        return kColorForIDYellow;
    case IDForColor::Green:
        return kColorForIDGreen;
    case IDForColor::Aqua:
        return kColorForIDAqua;
    case IDForColor::Blue:
        return kColorForIDBlue;
    case IDForColor::Purple:
        return kColorForIDPurple;
    }
    return kColorForIDNoColor;
}

void insertTrack(
        QSqlDatabase& database,
        rekordbox_pdb_t::track_row_t* track,
        QSqlQuery& query,
        QSqlQuery& queryInsertIntoDevicePlaylistTracks,
        QMap<uint32_t, QString>& artistsMap,
        QMap<uint32_t, QString>& albumsMap,
        QMap<uint32_t, QString>& genresMap,
        QMap<uint32_t, QString>& keysMap,
        const QString& devicePath,
        const QString& device,
        const QString& dbPath,
        int audioFilesCount) {
    int rbID = static_cast<int>(track->id());
    QString title = getText(track->title());
    QString artist = artistsMap[track->artist_id()];
    QString album = albumsMap[track->album_id()];
    QString year = QString::number(track->year());
    QString genre = genresMap[track->genre_id()];
    QString location = devicePath + getText(track->file_path());
    float bpm = static_cast<float>(track->tempo() / 100.0);
    int bitrate = static_cast<int>(track->bitrate());
    QString key = keysMap[track->key_id()];
    int playtime = static_cast<int>(track->duration());
    int rating = static_cast<int>(track->rating());
    QString comment = getText(track->comment());
    QString tracknumber = QString::number(track->track_number());
    QString anlzPath = devicePath + getText(track->analyze_path());

    query.bindValue(":rb_id", rbID);
    query.bindValue(":pdb_path", dbPath);
    query.bindValue(":artist", artist);
    query.bindValue(":title", title);
    query.bindValue(":album", album);
    query.bindValue(":genre", genre);
    query.bindValue(":year", year);
    query.bindValue(":duration", playtime);
    query.bindValue(":location", location);
    query.bindValue(":rating", rating);
    query.bindValue(":comment", comment);
    query.bindValue(":tracknumber", tracknumber);
    query.bindValue(":key", key);
    // Store the semantic key alongside its Rekordbox spelling: it is what the
    // Key column is sorted by, and it lets the column be rendered in the
    // notation the user picked. Invalid keys fall back to the text above.
    query.bindValue(":key_id",
            static_cast<int>(KeyUtils::guessKeyFromText(key)));
    query.bindValue(":bpm", bpm);
    query.bindValue(":bitrate", bitrate);
    query.bindValue(":analyze_path", anlzPath);
    query.bindValue(":device", device);
    query.bindValue(":color",
            mixxx::RgbColor::toQVariant(
                    colorFromID(static_cast<int>(track->color_id()))));

    if (!query.exec()) {
        LOG_FAILED_QUERY(query);
    }

    int trackID = -1;
    QSqlQuery finderQuery(database);
    finderQuery.prepare("select id from " + kRekordboxLibraryTable +
            " where rb_id=:rb_id and device=:device");
    finderQuery.bindValue(":rb_id", rbID);
    finderQuery.bindValue(":device", device);

    if (!finderQuery.exec()) {
        LOG_FAILED_QUERY(finderQuery)
                << "rbID:" << rbID;
    }

    if (finderQuery.next()) {
        trackID = finderQuery.value(finderQuery.record().indexOf("id")).toInt();
    }

    // Insert into device all tracks playlist
    queryInsertIntoDevicePlaylistTracks.bindValue(":track_id", trackID);
    queryInsertIntoDevicePlaylistTracks.bindValue(":position", audioFilesCount);

    if (!queryInsertIntoDevicePlaylistTracks.exec()) {
        LOG_FAILED_QUERY(queryInsertIntoDevicePlaylistTracks)
                << "trackID:" << trackID
                << "position:" << audioFilesCount;
    }
}

void buildPlaylistTree(
        QSqlDatabase& database,
        TreeItem* parent,
        uint32_t parentID,
        QMap<uint32_t, QString>& playlistNameMap,
        QMap<uint32_t, bool>& playlistIsFolderMap,
        QMap<uint32_t, QMap<uint32_t, uint32_t>>& playlistTreeMap,
        QMap<uint32_t, QMap<uint32_t, uint32_t>>& playlistTrackMap,
        const QString& playlistPath,
        const QString& device,
        bool oneLibrary = false);

QString parseDeviceDB(mixxx::DbConnectionPoolPtr dbConnectionPool, TreeItem* deviceItem) {
    // The pooler limits the lifetime all thread-local connections,
    // that should be closed immediately before exiting this function.
    const mixxx::DbConnectionPooler dbConnectionPooler(dbConnectionPool);
    QSqlDatabase database = mixxx::DbConnectionPooled(dbConnectionPool);

    //Open the database connection in this thread.
    VERIFY_OR_DEBUG_ASSERT(database.isOpen()) {
        qDebug() << "Failed to open database for Rekordbox parser."
                 << database.lastError();
        return QString();
    }

    //Give thread a low priority
    QThread* thisThread = QThread::currentThread();
    thisThread->setPriority(QThread::LowPriority);
    return mixxx::rekordbox::importDevice(database, deviceItem);
}
}

bool mixxx::rekordbox::createDeviceTables(QSqlDatabase& database) {
    return createLibraryTable(database, kRekordboxLibraryTable) &&
            createPlaylistsTable(database, kRekordboxPlaylistsTable) &&
            createPlaylistTracksTable(database, kRekordboxPlaylistTracksTable);
}

QString mixxx::rekordbox::importDevice(QSqlDatabase& database, TreeItem* deviceItem) {
    QString device = deviceItem->getLabel();
    QString devicePath = deviceItem->getData().toList().at(0).toString();

    qDebug() << "parseDeviceDB device: " << device << " devicePath: " << devicePath;

    const QString dbPath = findRekordboxDatabasePath(devicePath);

    if (dbPath.isEmpty()) {
        return devicePath;
    }

    ScopedTransaction transaction(database);

    QSqlQuery query(database);
    query.prepare("INSERT INTO " + kRekordboxLibraryTable +
            " (rb_id, pdb_path, artist, title, album, year,"
            "genre,comment,tracknumber,bpm, bitrate,duration, location,"
            "rating,key,key_id,analyze_path,device,color) VALUES (:rb_id, :pdb_path, :artist, "
            ":title, :album, :year,:genre,"
            ":comment, :tracknumber,:bpm, :bitrate,:duration, :location,"
            ":rating,:key,:key_id,:analyze_path,:device,:color)");

    int audioFilesCount = 0;

    // Create a playlist for all the tracks on a device
    int playlistID = createDevicePlaylist(database, devicePath);

    QSqlQuery queryInsertIntoDevicePlaylistTracks(database);
    queryInsertIntoDevicePlaylistTracks.prepare(
            "INSERT INTO " + kRekordboxPlaylistTracksTable +
            " (playlist_id, track_id, position) "
            "VALUES (:playlist_id, :track_id, :position)");

    queryInsertIntoDevicePlaylistTracks.bindValue(":playlist_id", playlistID);

    // Access to the device was requested on the main thread before this
    // worker started (see RekordboxFeature::activateChild()); no dialogs can
    // be shown here. Keep the security token open while the database is read.
    mixxx::FileInfo fileInfo(dbPath);
    const auto securityToken = Sandbox::openSecurityToken(&fileInfo, true);
    if (!Sandbox::canAccess(&fileInfo)) {
        return QString();
    }
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (dbPath.endsWith(QStringLiteral("exportLibrary.db"), Qt::CaseInsensitive)) {
        QFile file(dbPath);
        if (mixxx::rekordbox::hasOneLibrarySidecars(dbPath) ||
                !file.open(QIODevice::ReadOnly) || file.size() > 256 * 1024 * 1024) {
            return QString();
        }
        const auto data = file.readAll();
        if (file.error() != QFileDevice::NoError || data.size() != file.size() ||
                mixxx::rekordbox::hasOneLibrarySidecars(dbPath)) {
            return QString();
        }
        const auto contents = mixxx::rekordbox::readOneLibrary(data);
        if (!contents.valid) {
            qWarning() << "Could not authenticate or read Rekordbox OneLibrary";
            return QString();
        }
        const QDir root(devicePath);
        for (const auto& track : contents.tracks) {
            const auto location = mixxx::rekordbox::resolveOneLibraryPath(root, track.path);
            if (location.isEmpty()) {
                continue;
            }
            query.bindValue(":rb_id", track.id);
            query.bindValue(":pdb_path", dbPath);
            query.bindValue(":artist", track.artist);
            query.bindValue(":title", track.title);
            query.bindValue(":album", track.album);
            query.bindValue(":year", track.year);
            query.bindValue(":genre", track.genre);
            query.bindValue(":comment", track.comment);
            query.bindValue(":tracknumber", QString::number(track.trackNumber));
            query.bindValue(":bpm", track.bpm100 / 100.0);
            query.bindValue(":bitrate", track.bitrate);
            query.bindValue(":duration", track.durationSeconds);
            query.bindValue(":location", location);
            query.bindValue(":rating", track.rating);
            query.bindValue(":key", track.key);
            query.bindValue(":key_id", static_cast<int>(KeyUtils::guessKeyFromText(track.key)));
            query.bindValue(":analyze_path",
                    mixxx::rekordbox::resolveOneLibraryPath(root, track.analysisPath));
            query.bindValue(":device", device);
            query.bindValue(":color", mixxx::RgbColor::toQVariant(colorFromID(0)));
            if (!query.exec()) {
                LOG_FAILED_QUERY(query);
                continue;
            }
            const auto localId = query.lastInsertId().toInt();
            queryInsertIntoDevicePlaylistTracks.bindValue(":track_id", localId);
            queryInsertIntoDevicePlaylistTracks.bindValue(":position", audioFilesCount++);
            if (!queryInsertIntoDevicePlaylistTracks.exec()) {
                LOG_FAILED_QUERY(queryInsertIntoDevicePlaylistTracks);
            }
        }
        QMap<uint32_t, QString> names;
        QMap<uint32_t, bool> folders;
        QMap<uint32_t, QMap<uint32_t, uint32_t>> tree;
        QMap<uint32_t, QMap<uint32_t, uint32_t>> tracks;
        for (const auto& playlist : contents.playlists) {
            names.insert(playlist.id, playlist.name);
            folders.insert(playlist.id, playlist.folder);
            auto& children = tree[playlist.parent];
            children.insert(children.size(), playlist.id);
            for (auto it = playlist.tracks.cbegin(); it != playlist.tracks.cend(); ++it) {
                tracks[playlist.id].insert(tracks[playlist.id].size() + 1, it.value());
            }
        }
        buildPlaylistTree(database, deviceItem, 0, names, folders, tree, tracks, devicePath, device, true);
        transaction.commit();
        return devicePath;
    }
#endif
    std::ifstream ifs(dbPath.toStdString(), std::ifstream::binary);
    kaitai::kstream ks(&ifs);

    rekordbox_pdb_t rekordboxDB = rekordbox_pdb_t(&ks);

    // There are other types of tables (eg. COLOR), these are the only ones we are
    // interested at the moment. Perhaps when/if
    // https://github.com/mixxxdj/mixxx/issues/6852
    // is completed, this can be revisited.
    // Attempt was made to also recover HISTORY
    // playlists (which are found on removable Rekordbox devices), however
    // they didn't appear to contain valid row_ref_t structures.
    constexpr int totalTables = 8;

    rekordbox_pdb_t::page_type_t tableOrder[totalTables] = {
            rekordbox_pdb_t::PAGE_TYPE_KEYS,
            rekordbox_pdb_t::PAGE_TYPE_GENRES,
            rekordbox_pdb_t::PAGE_TYPE_ARTISTS,
            rekordbox_pdb_t::PAGE_TYPE_ALBUMS,
            rekordbox_pdb_t::PAGE_TYPE_PLAYLIST_ENTRIES,
            rekordbox_pdb_t::PAGE_TYPE_TRACKS,
            rekordbox_pdb_t::PAGE_TYPE_PLAYLIST_TREE,
            rekordbox_pdb_t::PAGE_TYPE_HISTORY};

    QMap<uint32_t, QString> keysMap;
    QMap<uint32_t, QString> genresMap;
    QMap<uint32_t, QString> artistsMap;
    QMap<uint32_t, QString> albumsMap;
    QMap<uint32_t, QString> playlistNameMap;
    QMap<uint32_t, bool> playlistIsFolderMap;
    QMap<uint32_t, QMap<uint32_t, uint32_t>> playlistTreeMap;
    QMap<uint32_t, QMap<uint32_t, uint32_t>> playlistTrackMap;

    bool folderOrPlaylistFound = false;

    for (int tableOrderIndex = 0; tableOrderIndex < totalTables; tableOrderIndex++) {
        for (const auto& table : *rekordboxDB.tables()) {
            if (table->type() == tableOrder[tableOrderIndex]) {
                uint16_t lastIndex = table->last_page()->index();
                rekordbox_pdb_t::page_ref_t* currentRef = table->first_page();

                while (true) {
                    rekordbox_pdb_t::page_t* page = currentRef->body();

                    if (page->is_data_page()) {
                        for (const auto& rowgroup : *page->row_groups()) {
                            for (const auto& rowRef : *rowgroup->rows()) {
                                if (rowRef->present()) {
                                    switch (tableOrder[tableOrderIndex]) {
                                    case rekordbox_pdb_t::PAGE_TYPE_KEYS: {
                                        auto* key =
                                                static_cast<rekordbox_pdb_t::key_row_t*>(
                                                        rowRef->body());
                                        keysMap[key->id()] = getText(key->name());
                                    } break;
                                    case rekordbox_pdb_t::PAGE_TYPE_GENRES: {
                                        auto* genre =
                                                static_cast<rekordbox_pdb_t::genre_row_t*>(
                                                        rowRef->body());
                                        genresMap[genre->id()] = getText(genre->name());
                                    } break;
                                    case rekordbox_pdb_t::PAGE_TYPE_ARTISTS: {
                                        auto* artist =
                                                static_cast<rekordbox_pdb_t::artist_row_t*>(
                                                        rowRef->body());
                                        artistsMap[artist->id()] = getText(artist->name());
                                    } break;
                                    case rekordbox_pdb_t::PAGE_TYPE_ALBUMS: {
                                        auto* album =
                                                static_cast<rekordbox_pdb_t::album_row_t*>(
                                                        rowRef->body());
                                        albumsMap[album->id()] = getText(album->name());
                                    } break;
                                    case rekordbox_pdb_t::PAGE_TYPE_PLAYLIST_ENTRIES: {
                                        auto* playlistEntry =
                                                static_cast<rekordbox_pdb_t::playlist_entry_row_t*>(
                                                        rowRef->body());
                                        playlistTrackMap
                                                [playlistEntry->playlist_id()]
                                                [playlistEntry->entry_index()] =
                                                        playlistEntry
                                                                ->track_id();
                                    } break;
                                    case rekordbox_pdb_t::PAGE_TYPE_TRACKS: {
                                        insertTrack(database,
                                                static_cast<rekordbox_pdb_t::track_row_t*>(
                                                        rowRef->body()),
                                                query,
                                                queryInsertIntoDevicePlaylistTracks,
                                                artistsMap,
                                                albumsMap,
                                                genresMap,
                                                keysMap,
                                                devicePath,
                                                device,
                                                dbPath,
                                                audioFilesCount);

                                        audioFilesCount++;
                                    } break;
                                    case rekordbox_pdb_t::PAGE_TYPE_PLAYLIST_TREE: {
                                        auto* playlistTree =
                                                static_cast<rekordbox_pdb_t::playlist_tree_row_t*>(
                                                        rowRef->body());

                                        playlistNameMap[playlistTree->id()] =
                                                getText(playlistTree->name());
                                        playlistIsFolderMap[playlistTree
                                                                    ->id()] =
                                                playlistTree->is_folder();
                                        playlistTreeMap
                                                [playlistTree->parent_id()]
                                                [playlistTree->sort_order()] =
                                                        playlistTree->id();

                                        folderOrPlaylistFound = true;
                                    } break;
                                    default:
                                        // we currently don't handle any other
                                        // data, even though there is more.
                                        break;
                                    }
                                }
                            }
                        }
                    }

                    if (currentRef->index() == lastIndex) {
                        break;
                    } else {
                        currentRef = page->next_page();
                    }
                }
            }
        }
    }

    if (audioFilesCount > 0 || folderOrPlaylistFound) {
        // If we have found anything, recursively build playlist/folder TreeItem children
        // for the original device TreeItem
        buildPlaylistTree(database,
                deviceItem,
                0,
                playlistNameMap,
                playlistIsFolderMap,
                playlistTreeMap,
                playlistTrackMap,
                devicePath,
                device);
    }

    qDebug() << "Found: " << audioFilesCount << " audio files in Rekordbox device " << device;

    transaction.commit();

    return devicePath;
}

namespace {
void buildPlaylistTree(
        QSqlDatabase& database,
        TreeItem* parent,
        uint32_t parentID,
        QMap<uint32_t, QString>& playlistNameMap,
        QMap<uint32_t, bool>& playlistIsFolderMap,
        QMap<uint32_t, QMap<uint32_t, uint32_t>>& playlistTreeMap,
        QMap<uint32_t, QMap<uint32_t, uint32_t>>& playlistTrackMap,
        const QString& playlistPath,
        const QString& device,
        bool oneLibrary) {
    for (uint32_t childIndex = 0;
            childIndex < (uint32_t)playlistTreeMap[parentID].size();
            childIndex++) {
        uint32_t childID = playlistTreeMap[parentID][childIndex];
        if (childID == 0) {
            continue;
        }
        QString playlistItemName = playlistNameMap[childID];

        QString currentPath = playlistPath + kPLaylistPathDelimiter + playlistItemName;

        TreeItem* child = parent->appendChild(playlistItemName,
                QVariant(QList<QString>{currentPath, IS_NOT_RECORDBOX_DEVICE}));

        if (oneLibrary) {
            child->setData(QVariant(QVariantList{currentPath, IS_NOT_RECORDBOX_DEVICE,
                    childID, playlistIsFolderMap[childID]}));
        }

        // Create a playlist for this child
        QSqlQuery queryInsertIntoPlaylist(database);
        queryInsertIntoPlaylist.prepare(
                "INSERT INTO " + kRekordboxPlaylistsTable +
                " (name) "
                "VALUES (:name)");

        queryInsertIntoPlaylist.bindValue(":name", currentPath);

        if (!queryInsertIntoPlaylist.exec()) {
            LOG_FAILED_QUERY(queryInsertIntoPlaylist)
                    << "currentPath" << currentPath;
            return;
        }

        QSqlQuery idQuery(database);
        idQuery.prepare("select id from " + kRekordboxPlaylistsTable + " where name=:path");
        idQuery.bindValue(":path", currentPath);

        if (!idQuery.exec()) {
            LOG_FAILED_QUERY(idQuery)
                    << "currentPath" << currentPath;
            return;
        }

        int playlistID = kInvalidPlaylistId;
        while (idQuery.next()) {
            playlistID = idQuery.value(idQuery.record().indexOf("id")).toInt();
        }

        QSqlQuery queryInsertIntoPlaylistTracks(database);
        queryInsertIntoPlaylistTracks.prepare(
                "INSERT INTO " + kRekordboxPlaylistTracksTable +
                " (playlist_id, track_id, position) "
                "VALUES (:playlist_id, :track_id, :position)");

        if (playlistTrackMap.contains(childID)) {
            // Add playlist tracks for children
            for (uint32_t trackIndex = 1; trackIndex <=
                    static_cast<uint32_t>(playlistTrackMap[childID].size());
                    trackIndex++) {
                uint32_t rbTrackID = playlistTrackMap[childID][trackIndex];

                QSqlQuery finderQuery(database);
                finderQuery.prepare("select id from " + kRekordboxLibraryTable +
                        " where rb_id=:rb_id and device=:device");
                finderQuery.bindValue(":rb_id", rbTrackID);
                finderQuery.bindValue(":device", device);

                if (!finderQuery.exec()) {
                    LOG_FAILED_QUERY(finderQuery)
                            << "rbTrackID:" << rbTrackID
                            << "device:" << device;
                    return;
                }

                if (!finderQuery.next()) {
                    continue;
                }
                const int trackID = finderQuery.value(0).toInt();

                queryInsertIntoPlaylistTracks.bindValue(":playlist_id", playlistID);
                queryInsertIntoPlaylistTracks.bindValue(":track_id", trackID);
                queryInsertIntoPlaylistTracks.bindValue(":position", static_cast<int>(trackIndex));

                if (!queryInsertIntoPlaylistTracks.exec()) {
                    LOG_FAILED_QUERY(queryInsertIntoPlaylistTracks)
                            << "playlistID:" << playlistID
                            << "trackID:" << trackID
                            << "trackIndex:" << trackIndex;

                    return;
                }
            }
        }

        if (playlistIsFolderMap[childID]) {
            // If this child is a folder (playlists are only leaf nodes), build playlist tree for it
            buildPlaylistTree(database,
                    child,
                    childID,
                    playlistNameMap,
                    playlistIsFolderMap,
                    playlistTreeMap,
                    playlistTrackMap,
                    currentPath,
                    device,
                    oneLibrary);
        }
    }
}

void clearDeviceTables(QSqlDatabase& database, TreeItem* child) {
    const auto path = child->getData().toList().value(0).toString();
    if (path.isEmpty()) {
        return;
    }
    ScopedTransaction transaction(database);
    const QString prefix = path + kPLaylistPathDelimiter;
    const auto predicate = QStringLiteral("name=? OR substr(name,1,length(?))=?");
    QSqlQuery query(database);
    for (const auto& sql : {
                 QStringLiteral("DELETE FROM rekordbox_playlist_tracks WHERE playlist_id IN "
                                "(SELECT id FROM rekordbox_playlists WHERE %1)").arg(predicate),
                 QStringLiteral("DELETE FROM rekordbox_playlists WHERE %1").arg(predicate)}) {
        query.prepare(sql);
        query.addBindValue(path);
        query.addBindValue(prefix);
        query.addBindValue(prefix);
        if (!query.exec()) {
            LOG_FAILED_QUERY(query);
            return;
        }
    }
    query.prepare(QStringLiteral("DELETE FROM rekordbox_library WHERE device=?"));
    query.addBindValue(child->getLabel());
    if (!query.exec()) {
        LOG_FAILED_QUERY(query);
        return;
    }
    transaction.commit();
}

mixxx::audio::FramePos anlzLoopEndFrame(
        uint32_t time, int timingOffset, double sampleRateKhz) {
    const double offsetTime = std::max(1.0, static_cast<double>(time) - timingOffset);
    return mixxx::audio::FramePos(sampleRateKhz * offsetTime);
}

void setHotCue(TrackPointer track,
        mixxx::audio::FramePos startPosition,
        mixxx::audio::FramePos endPosition,
        int id,
        const QString& label,
        mixxx::RgbColor::optional_t color) {
    CuePointer pCue;
    const QList<CuePointer> cuePoints = track->getCuePoints();
    for (const CuePointer& trackCue : cuePoints) {
        if (trackCue->getHotCue() == id) {
            pCue = trackCue;
            break;
        }
    }

    mixxx::CueType type = mixxx::CueType::HotCue;
    if (endPosition.isValid()) {
        type = mixxx::CueType::Loop;
    }

    if (pCue) {
        if (type == mixxx::CueType::HotCue) {
            pCue->setType(type);
        }
        pCue->setStartAndEndPosition(startPosition, endPosition);
        if (type == mixxx::CueType::Loop) {
            pCue->setType(type);
        }
    } else {
        pCue = track->createAndAddCue(
                type,
                id,
                startPosition,
                endPosition);
    }
    pCue->setLabel(label);
    if (color) {
        pCue->setColor(*color);
    }
}

void readAnalyze(TrackPointer track,
        mixxx::audio::SampleRate sampleRate,
        int timingOffset,
        bool ignoreCues,
        const QString& anlzPath) {
    if (!QFile(anlzPath).exists()) {
        return;
    }

    qDebug() << "Rekordbox ANLZ path:" << anlzPath << " for: " << track->getTitle();

    // Hold sandbox access for the ANLZ file while it is read.
    mixxx::FileInfo anlzFileInfo(anlzPath);
    const auto securityToken = Sandbox::openSecurityToken(&anlzFileInfo, true);
    std::ifstream ifs(anlzPath.toStdString(), std::ifstream::binary);
    kaitai::kstream ks(&ifs);

    rekordbox_anlz_t anlz = rekordbox_anlz_t(&ks);

    const double sampleRateKhz = sampleRate / 1000.0;

    QList<memory_cue_loop_t> memoryCuesAndLoops;
    int lastHotCueIndex = 0;

    for (const auto& section : *anlz.sections()) {
        switch (section->fourcc()) {
        case rekordbox_anlz_t::SECTION_TAGS_BEAT_GRID: {
            if (!ignoreCues) {
                break;
            }

            auto* beatGridTag =
                    static_cast<rekordbox_anlz_t::beat_grid_tag_t*>(
                            section->body());

            QVector<mixxx::audio::FramePos> beats;

            for (const auto& beat : *beatGridTag->beats()) {
                int time = static_cast<int>(beat->time()) - timingOffset;
                // Ensure no offset times are less than 1
                if (time < 1) {
                    time = 1;
                }
                beats << mixxx::audio::FramePos(sampleRateKhz * static_cast<double>(time));
            }

            const auto pBeats = mixxx::Beats::fromBeatPositions(
                    sampleRate,
                    beats,
                    mixxx::rekordboxconstants::beatsSubversion);
            track->trySetBeats(pBeats);
        } break;
        case rekordbox_anlz_t::SECTION_TAGS_CUES: {
            if (ignoreCues) {
                break;
            }

            auto* cuesTag =
                    static_cast<rekordbox_anlz_t::cue_tag_t*>(
                            section->body());

            for (const auto& cueEntry : *cuesTag->cues()) {
                int time = static_cast<int>(cueEntry->time()) - timingOffset;
                // Ensure no offset times are less than 1
                if (time < 1) {
                    time = 1;
                }
                const auto position = mixxx::audio::FramePos(
                        sampleRateKhz * static_cast<double>(time));

                switch (cuesTag->type()) {
                case rekordbox_anlz_t::CUE_LIST_TYPE_MEMORY_CUES: {
                    switch (cueEntry->type()) {
                    case rekordbox_anlz_t::CUE_ENTRY_TYPE_MEMORY_CUE: {
                        memory_cue_loop_t memoryCue;
                        memoryCue.startPosition = position;
                        memoryCue.endPosition = mixxx::audio::kInvalidFramePos;
                        memoryCue.color = mixxx::RgbColor::nullopt();
                        memoryCuesAndLoops << memoryCue;
                    } break;
                    case rekordbox_anlz_t::CUE_ENTRY_TYPE_LOOP: {
                        int endTime = static_cast<int>(cueEntry->loop_time()) - timingOffset;
                        // Ensure no offset times are less than 1
                        if (endTime < 1) {
                            endTime = 1;
                        }

                        memory_cue_loop_t loop;
                        loop.startPosition = position;
                        loop.endPosition = mixxx::audio::FramePos(
                                sampleRateKhz * static_cast<double>(endTime));
                        loop.color = mixxx::RgbColor::nullopt();
                        memoryCuesAndLoops << loop;
                    } break;
                    }
                } break;
                case rekordbox_anlz_t::CUE_LIST_TYPE_HOT_CUES: {
                    auto endPosition = mixxx::audio::kInvalidFramePos;
                    if (cueEntry->type() == rekordbox_anlz_t::CUE_ENTRY_TYPE_LOOP) {
                        endPosition = anlzLoopEndFrame(
                                cueEntry->loop_time(), timingOffset, sampleRateKhz);
                        if (endPosition <= position) {
                            break;
                        }
                    }
                    int hotCueIndex = static_cast<int>(cueEntry->hot_cue() - 1);
                    if (hotCueIndex > lastHotCueIndex) {
                        lastHotCueIndex = hotCueIndex;
                    }
                    setHotCue(
                            track,
                            position,
                            endPosition,
                            hotCueIndex,
                            QString(),
                            mixxx::RgbColor::nullopt());
                } break;
                }
            }
        } break;
        case rekordbox_anlz_t::SECTION_TAGS_CUES_2: {
            if (ignoreCues) {
                break;
            }

            auto* cuesExtendedTag =
                    static_cast<rekordbox_anlz_t::cue_extended_tag_t*>(
                            section->body());

            for (const auto& cueExtendedEntry : *cuesExtendedTag->cues()) {
                int time = static_cast<int>(cueExtendedEntry->time()) - timingOffset;
                // Ensure no offset times are less than 1
                if (time < 1) {
                    time = 1;
                }
                const auto position = mixxx::audio::FramePos(
                        sampleRateKhz * static_cast<double>(time));

                switch (cuesExtendedTag->type()) {
                case rekordbox_anlz_t::CUE_LIST_TYPE_MEMORY_CUES: {
                    switch (cueExtendedEntry->type()) {
                    case rekordbox_anlz_t::CUE_ENTRY_TYPE_MEMORY_CUE: {
                        memory_cue_loop_t memoryCue;
                        memoryCue.startPosition = position;
                        memoryCue.endPosition = mixxx::audio::kInvalidFramePos;
                        memoryCue.comment = fromUtf16BeString(cueExtendedEntry->comment());
                        memoryCue.color = colorFromID(static_cast<int>(
                                cueExtendedEntry->color_id()));
                        memoryCuesAndLoops << memoryCue;
                    } break;
                    case rekordbox_anlz_t::CUE_ENTRY_TYPE_LOOP: {
                        int endTime =
                                static_cast<int>(
                                        cueExtendedEntry->loop_time()) -
                                timingOffset;
                        // Ensure no offset times are less than 1
                        if (endTime < 1) {
                            endTime = 1;
                        }

                        memory_cue_loop_t loop;
                        loop.startPosition = position;
                        loop.endPosition = mixxx::audio::FramePos(
                                sampleRateKhz * static_cast<double>(endTime));
                        loop.comment = fromUtf16BeString(cueExtendedEntry->comment());
                        loop.color = colorFromID(static_cast<int>(cueExtendedEntry->color_id()));
                        memoryCuesAndLoops << loop;
                    } break;
                    }
                } break;
                case rekordbox_anlz_t::CUE_LIST_TYPE_HOT_CUES: {
                    auto endPosition = mixxx::audio::kInvalidFramePos;
                    if (cueExtendedEntry->type() ==
                            rekordbox_anlz_t::CUE_ENTRY_TYPE_LOOP) {
                        endPosition = anlzLoopEndFrame(
                                cueExtendedEntry->loop_time(), timingOffset, sampleRateKhz);
                        if (endPosition <= position) {
                            break;
                        }
                    }
                    int hotCueIndex = static_cast<int>(cueExtendedEntry->hot_cue() - 1);
                    if (hotCueIndex > lastHotCueIndex) {
                        lastHotCueIndex = hotCueIndex;
                    }
                    setHotCue(track,
                            position,
                            endPosition,
                            hotCueIndex,
                            fromUtf16BeString(cueExtendedEntry->comment()),
                            mixxx::RgbColor(qRgb(
                                    static_cast<int>(
                                            cueExtendedEntry->color_red()),
                                    static_cast<int>(
                                            cueExtendedEntry->color_green()),
                                    static_cast<int>(cueExtendedEntry
                                                    ->color_blue()))));
                } break;
                }
            }
        } break;
        default:
            break;
        }
    }

    if (memoryCuesAndLoops.size() > 0) {
        std::sort(memoryCuesAndLoops.begin(),
                memoryCuesAndLoops.end(),
                [](const memory_cue_loop_t& a, const memory_cue_loop_t& b)
                        -> bool { return a.startPosition < b.startPosition; });

        bool mainCueFound = false;

        // Add memory cues and loops
        for (int memoryCueOrLoopIndex = 0;
                memoryCueOrLoopIndex < memoryCuesAndLoops.size();
                memoryCueOrLoopIndex++) {
            memory_cue_loop_t memoryCueOrLoop = memoryCuesAndLoops[memoryCueOrLoopIndex];

            if (!mainCueFound && !memoryCueOrLoop.endPosition.isValid()) {
                // Set first chronological memory cue as Mixxx MainCue
                track->setMainCuePosition(memoryCueOrLoop.startPosition);
                CuePointer pMainCue = track->findCueByType(mixxx::CueType::MainCue);
                pMainCue->setLabel(memoryCueOrLoop.comment);
                pMainCue->setColor(*memoryCueOrLoop.color);
                mainCueFound = true;
            } else {
                // Mixxx v2.4 will feature multiple loops, so these saved here will be usable
                // For 2.3, Mixxx treats them as hotcues and the first one will be loaded as the single loop Mixxx supports
                lastHotCueIndex++;
                setHotCue(
                        track,
                        memoryCueOrLoop.startPosition,
                        memoryCueOrLoop.endPosition,
                        lastHotCueIndex,
                        memoryCueOrLoop.comment,
                        memoryCueOrLoop.color);
            }
        }
    }
}

} // anonymous namespace

RekordboxPlaylistModel::RekordboxPlaylistModel(QObject* parent,
        TrackCollectionManager* trackCollectionManager,
        QSharedPointer<BaseTrackCache> trackSource,
        UserSettingsPointer settings)
        : BaseExternalPlaylistModel(parent,
                  trackCollectionManager,
                  "mixxx.db.model.rekordbox.playlistmodel",
                  kRekordboxPlaylistsTable,
                  kRekordboxPlaylistTracksTable,
                  trackSource),
          m_commentSettings(std::move(settings)),
          m_commentCache(std::move(trackSource)) {
}

void RekordboxPlaylistModel::addMembershipActions(QMenu* menu, const QModelIndexList& indices) {
    if (auto* feature = qobject_cast<RekordboxFeature*>(parent())) {
        feature->addMembershipActions(menu, indices);
    }
}

QVariant RekordboxPlaylistModel::rawValue(const QModelIndex& index) const {
    if (index.isValid() && index.column() != 0 && !m_pendingEdits.isEmpty()) {
        const auto id = BaseSqlTableModel::rawValue(index.sibling(index.row(), 0)).toInt();
        const auto it = m_pendingEdits.constFind({id, index.column()});
        if (it != m_pendingEdits.cend() && !it->isEmpty()) {
            return it->last().value;
        }
    }
    return BaseSqlTableModel::rawValue(index);
}

QVariant RekordboxPlaylistModel::data(const QModelIndex& index, int role) const {
    if (index.isValid() && !m_pendingEdits.isEmpty() &&
            (role == Qt::FontRole || role == Qt::ToolTipRole)) {
        const auto id = BaseSqlTableModel::rawValue(index.sibling(index.row(), 0)).toInt();
        if (m_pendingEdits.contains({id, index.column()})) {
            if (role == Qt::ToolTipRole) {
                return tr("Saving Rekordbox edit…");
            }
            QFont font;
            font.setItalic(true);
            return font;
        }
    }
    return BaseExternalPlaylistModel::data(index, role);
}

void RekordboxPlaylistModel::notifyPendingEdit(TrackId id, int column) {
    for (const int row : getTrackRows(id)) {
        const auto cell = index(row, column);
        emit dataChanged(cell, cell);
    }
}

quint64 RekordboxPlaylistModel::addPendingEdit(TrackId id, int column, const QVariant& value) {
    const auto token = ++m_nextEditToken;
    m_pendingEdits[{id.toVariant().toInt(), column}].append({token, value});
    notifyPendingEdit(id, column);
    return token;
}

void RekordboxPlaylistModel::finishPendingEdit(TrackId id, int column, quint64 token) {
    const auto key = qMakePair(id.toVariant().toInt(), column);
    auto it = m_pendingEdits.find(key);
    if (it == m_pendingEdits.end()) {
        return;
    }
    auto& edits = it.value();
    for (auto edit = edits.begin(); edit != edits.end(); ++edit) {
        if (edit->token == token) {
            edits.erase(edit);
            break;
        }
    }
    if (edits.isEmpty()) {
        m_pendingEdits.erase(it);
    }
    notifyPendingEdit(id, column);
}

Qt::ItemFlags RekordboxPlaylistModel::flags(const QModelIndex& index) const {
    auto result = BaseExternalPlaylistModel::flags(index);
    if (index.isValid() && index.model() == this &&
            (index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_COMMENT) ||
                    index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_RATING) ||
                    index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_ARTIST) ||
                    index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_ALBUM) ||
                    index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TITLE) ||
                    index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_YEAR) ||
                    index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TRACKNUMBER) ||
                    index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_GENRE)) &&
            m_commentSettings->getValue(ConfigKey("[Library]", "EnableRekordboxCommentLab"), false)) {
        result |= Qt::ItemIsEditable;
    }
    return result;
}

bool RekordboxPlaylistModel::setData(
        const QModelIndex& index, const QVariant& value, int role) {
    if (role != Qt::EditRole || !flags(index).testFlag(Qt::ItemIsEditable)) {
        return false;
    }
    const bool rating = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_RATING);
    const bool comment = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_COMMENT);
    const bool artist = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_ARTIST);
    const bool album = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_ALBUM);
    const bool title = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TITLE);
    const bool year = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_YEAR);
    const bool trackNumber = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TRACKNUMBER);
    const bool genre = index.column() == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_GENRE);
    if ((!rating && !comment && !artist && !album && !genre && !title && !year && !trackNumber) ||
            (rating && !value.canConvert<StarRating>())) {
        return false;
    }
    const auto previous = index.data(Qt::EditRole).toString();
    const auto oldRating = rating ? index.data(Qt::EditRole).value<StarRating>().starCount() : 0;
    const auto newRating = rating ? value.value<StarRating>().starCount() : 0;
    if ((rating && oldRating == newRating) || (!rating && value.toString() == previous)) {
        return true;
    }
    const auto localId = BaseSqlTableModel::getTrackId(index);
    auto target = mixxx::rekordbox::configuredWriteTarget(
            m_commentSettings->getValue(ConfigKey("[Library]", "EnableRekordboxUsbWrites"), false));
    target.moveMedia = m_commentSettings->getValue(ConfigKey("[Library]", "MoveRekordboxMedia"), false);
    const auto directory = QDir(m_commentSettings->getSettingsPath()).absoluteFilePath(
            target.path.isEmpty() && !target.useSelectedDevice ? QStringLiteral("rekordbox-copies")
                                                               : QStringLiteral("."));
    bool oldNumberOk = false;
    bool newNumberOk = false;
    const int oldNumber = previous.toInt(&oldNumberOk);
    const int newNumber = value.toString().toInt(&newNumberOk);
    if ((year || trackNumber) && (!oldNumberOk || !newNumberOk)) {
        return false;
    }
    auto* feature = qobject_cast<RekordboxFeature*>(parent());
    if (!feature || feature->m_playlistWritePending || !feature->m_playlistQueue.isEmpty() ||
            feature->m_tracksFuture.isRunning() || feature->m_devicesFuture.isRunning()) {
        return false;
    }
    using Field = RekordboxFeature::MetadataField;
    const auto field = rating ? Field::Rating : comment ? Field::Comment
            : artist ? Field::Artist : album ? Field::Album : genre ? Field::Genre
            : title ? Field::Title : year ? Field::Year : Field::TrackNumber;
    const auto raw = rating ? QVariant(newRating) : (year || trackNumber)
            ? QVariant(newNumber) : value;
    const auto token = addPendingEdit(localId, index.column(), raw);
    feature->queueMetadataEdit(field, localId.toVariant().toInt(), index.column(), token,
            rating ? QString::number(oldRating) : previous,
            rating ? QString::number(newRating) : value.toString(), directory, target);
    return true;
}

void RekordboxFeature::queueMetadataEdit(MetadataField field, int localId, int column, quint64 token,
        const QString& previous, const QString& value, const QString& directory,
        const mixxx::rekordbox::WriteTarget& target) {
    const auto pool = m_pLibrary->dbConnectionPool();
    ++m_pendingWrites;
    emit featureTitleChanged(this);
    using Result = QPair<QString, QString>;
    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher, localId, column, token] {
        const mixxx::rekordbox::ScopedTiming timing("metadata UI refresh");
        const auto result = watcher->result();
        watcher->deleteLater();
        --m_pendingWrites;
        emit featureTitleChanged(this);
        if (!result.first.isEmpty()) {
            m_trackSource->slotTracksAddedOrChanged({TrackId(QVariant(localId))});
        }
        m_pRekordboxPlaylistModel->finishPendingEdit(TrackId(QVariant(localId)), column, token);
        if (result.first.isEmpty()) {
            discardPlaylistQueue();
            QMessageBox::warning(nullptr, tr("Rekordbox edit"),
                    result.second.isEmpty() ? tr("Could not save. Check the source and field value.")
                                            : result.second);
        }
        QTimer::singleShot(0, this, &RekordboxFeature::drainPlaylistQueue);
    });
    watcher->setFuture(QtConcurrent::run(&m_writePool,
            [pool, field, localId, previous, value, directory, target]() -> Result {
                const mixxx::DbConnectionPooler pooler(pool);
                if (!pooler.isPooling()) {
                    return {{}, QObject::tr("Could not open the library database.")};
                }
                const QSqlDatabase db = mixxx::DbConnectionPooled(pool);
                QString error;
                QString saved;
                using namespace mixxx::rekordbox;
                switch (field) {
                case MetadataField::Comment:
                    saved = saveInlineComment(db, localId, previous, value, directory, true, target, &error);
                    break;
                case MetadataField::Rating:
                    saved = saveInlineRating(db, localId, previous.toInt(), value.toInt(), directory, true, target, &error);
                    break;
                case MetadataField::Year:
                    saved = saveInlineYear(db, localId, previous.toInt(), value.toInt(), directory, true, target, &error);
                    break;
                case MetadataField::TrackNumber:
                    saved = saveInlineTrackNumber(db, localId, previous.toInt(), value.toInt(), directory, true, target, &error);
                    break;
                case MetadataField::Title:
                    saved = saveInlineTitle(db, localId, previous, value, directory, true, target, &error);
                    break;
                case MetadataField::Artist:
                case MetadataField::Album:
                case MetadataField::Genre:
                    saved = saveInlineReference(db, localId,
                            field == MetadataField::Artist ? ReferenceField::Artist
                                    : field == MetadataField::Album ? ReferenceField::Album : ReferenceField::Genre,
                            previous, value, directory, true, target, &error);
                    break;
                }
                return {saved, error};
            }));
}

void RekordboxFeature::reviewLegacyMetadata(const mixxx::rekordbox::WriteTarget& target) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (m_pendingWrites) {
        QMessageBox::information(nullptr, tr("Rekordbox"), tr("Wait for the current edits to finish."));
        return;
    }
    ++m_pendingWrites;
    emit featureTitleChanged(this);
    m_playlistWritePending = true;
    using namespace mixxx::rekordbox;
    auto* preparation = new QFutureWatcher<LegacyReview>(this);
    const auto directory = m_pConfig->getSettingsPath();
    connect(preparation, &QFutureWatcher<LegacyReview>::finished, this,
            [this, preparation, target, directory] {
                const auto review = preparation->result();
                preparation->deleteLater();
                --m_pendingWrites;
                emit featureTitleChanged(this);
                m_playlistWritePending = false;
                if (!review.plan.valid) {
                    QMessageBox::warning(nullptr, tr("Review legacy metadata"),
                            tr("Close rekordbox and select matching authorized USB exports. No changes were made."));
                    return;
                }
                if (review.plan.changes.isEmpty()) {
                    QMessageBox::information(nullptr, tr("Review legacy metadata"),
                            tr("Artist, album and genre match for all tracks found in both exports."));
                    return;
                }
                QMessageBox question(QMessageBox::Question, tr("Review legacy metadata"),
                        tr("Copy these OneLibrary values to %1?")
                                .arg(QDir::toNativeSeparators(QFileInfo(target.path).dir().filePath(QStringLiteral("export.pdb")))),
                        QMessageBox::Yes | QMessageBox::Cancel);
                question.setTextFormat(Qt::PlainText);
                const auto details = review.plan.changes.join(QChar('\n'));
                if (review.plan.changes.size() <= 8 && details.size() <= 1000) {
                    question.setInformativeText(details);
                } else {
                    question.setInformativeText(tr("Review all %1 changes under Show Details.").arg(review.plan.changes.size()));
                    question.setDetailedText(details);
                }
                question.setDefaultButton(QMessageBox::Cancel);
                if (question.exec() != QMessageBox::Yes) {
                    return;
                }
                ++m_pendingWrites;
                emit featureTitleChanged(this);
                m_playlistWritePending = true;
                using Result = QPair<bool, QString>;
                auto* watcher = new QFutureWatcher<Result>(this);
                connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher] {
                    const auto result = watcher->result();
                    watcher->deleteLater();
                    --m_pendingWrites;
                    emit featureTitleChanged(this);
                    m_playlistWritePending = false;
                    if (result.first) {
                        QMessageBox::information(nullptr, tr("Review legacy metadata"), tr("Legacy metadata updated and verified."));
                    } else {
                        QMessageBox::warning(nullptr, tr("Review legacy metadata"), result.second);
                    }
                });
                watcher->setFuture(QtConcurrent::run(&m_writePool, [target, review, directory]() -> Result {
                    QString error;
                    const bool saved = saveLegacyReview(target, review, directory, &error);
                    return {saved, error};
                }));
            });
    preparation->setFuture(QtConcurrent::run(&m_writePool, [target] { return prepareLegacyReview(target); }));
#else
    Q_UNUSED(target);
#endif
}

void RekordboxPlaylistModel::initSortColumnMapping() {
    // Add a bijective mapping between the SortColumnIds and column indices
    for (int i = 0; i < static_cast<int>(TrackModel::SortColumnId::IdMax); ++i) {
        m_columnIndexBySortColumnId[i] = -1;
    }

    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Artist)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_ARTIST);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Title)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TITLE);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Album)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_ALBUM);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::AlbumArtist)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_ALBUMARTIST);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Year)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_YEAR);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Genre)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_GENRE);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Composer)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_COMPOSER);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Grouping)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_GROUPING);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::TrackNumber)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TRACKNUMBER);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::FileType)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_FILETYPE);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::NativeLocation)] =
            fieldIndex(ColumnCache::COLUMN_TRACKLOCATIONSTABLE_LOCATION);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Comment)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_COMMENT);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Duration)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_DURATION);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::BitRate)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_BITRATE);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Bpm)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_BPM);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::ReplayGain)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_REPLAYGAIN);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::DateTimeAdded)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_DATETIMEADDED);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::TimesPlayed)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TIMESPLAYED);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::LastPlayedAt)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_LAST_PLAYED_AT);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Rating)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_RATING);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Key)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_KEY);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Preview)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_PREVIEW);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Color)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_COLOR);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::CoverArt)] =
            fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_COVERART);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::Position)] =
            fieldIndex(ColumnCache::COLUMN_PLAYLISTTRACKSTABLE_POSITION);
    m_columnIndexBySortColumnId[static_cast<int>(
            TrackModel::SortColumnId::PlaylistDateTimeAdded)] =
            fieldIndex(ColumnCache::COLUMN_PLAYLISTTRACKSTABLE_DATETIMEADDED);

    m_sortColumnIdByColumnIndex.clear();
    for (int i = static_cast<int>(TrackModel::SortColumnId::IdMin);
            i < static_cast<int>(TrackModel::SortColumnId::IdMax);
            ++i) {
        TrackModel::SortColumnId sortColumn = static_cast<TrackModel::SortColumnId>(i);
        m_sortColumnIdByColumnIndex.insert(
                m_columnIndexBySortColumnId[static_cast<int>(sortColumn)],
                sortColumn);
    }
}

TrackPointer RekordboxPlaylistModel::getTrack(const QModelIndex& index) const {
    qDebug() << "RekordboxTrackModel::getTrack";

    TrackPointer track = BaseExternalPlaylistModel::getTrack(index);
    QString location = getFieldVariant(
            index, ColumnCache::COLUMN_TRACKLOCATIONSTABLE_LOCATION)
                               .toString();

    if (!QFile(location).exists()) {
        return track;
    }

    // The following code accounts for timing offsets required to
    // correctly align timing information (cue points, loops, beatgrids)
    // exported from Rekordbox. This is caused by different MP3
    // decoders treating MP3s encoded in a variety of different cases
    // differently. The mp3guessenc library is used to determine which
    // case the MP3 is classified in. See the following PR for more
    // detailed information:
    // https://github.com/mixxxdj/mixxx/pull/2119

    int timingOffset = 0;

    if (location.endsWith(".mp3", Qt::CaseInsensitive)) {
        int timingShiftCase = mp3guessenc_timing_shift_case(location.toStdString().c_str());

        qDebug() << "Timing shift case:" << timingShiftCase << "for MP3 file:" << location;

        switch (timingShiftCase) {
#ifdef __COREAUDIO__
        case EXIT_CODE_CASE_A:
            timingOffset = 12;
            break;
        case EXIT_CODE_CASE_B:
            timingOffset = 13;
            break;
        case EXIT_CODE_CASE_C:
            timingOffset = 26;
            break;
        case EXIT_CODE_CASE_D:
            timingOffset = 50;
            break;
#elif defined(__MAD__)
        case EXIT_CODE_CASE_A:
        case EXIT_CODE_CASE_D:
            timingOffset = 26;
            break;
#elif defined(__FFMPEG__)
        case EXIT_CODE_CASE_D:
            timingOffset = 26;
            break;
#endif
        }
    }

#ifdef __COREAUDIO__
    if (location.toLower().endsWith(".m4a")) {
        timingOffset = 48;
    }
#endif

    mixxx::audio::SampleRate sampleRate = track->getSampleRate();

    QString anlzPath =
            getFieldVariant(index, ColumnCache::COLUMN_REKORDBOX_ANALYZE_PATH)
                    .toString();
    QString anlzPathExt = anlzPath.left(anlzPath.length() - 3) + "EXT";

    if (QFile(anlzPathExt).exists()) {
        // Beatgrids appear to be only correct in legacy ANLZ file
        readAnalyze(track, sampleRate, timingOffset, true, anlzPath);
        readAnalyze(track, sampleRate, timingOffset, false, anlzPathExt);
    } else {
        readAnalyze(track, sampleRate, timingOffset, false, anlzPath);
    }

    // Assume that the key of the file the has been analyzed in Recordbox is correct
    // and prevent the AnalyzerKey from re-analyzing.
    // Form 5.4.3 Key format depends on the preferences option:
    // Classic: Abm,B,Ebm,F#,Bbm,Db,Fm,Ab,…,F#m,A,Dbm,E
    // Alphanumeric (Camelot): 1A,1B,2A,2B,3A,3B,4A,4B,…,11A,11B,12A,12B
    // Not reckognized: 1m, 01A
    // Earlier versions allow any format
    // Decision: We normalize the KeyText here to not write garbage to the
    // file metadata and it is unlikely to loose extra info.
    track->setKeys(KeyFactory::makeBasicKeysNormalized(
            getFieldVariant(index, ColumnCache::COLUMN_LIBRARYTABLE_KEY).toString(),
            mixxx::track::io::key::USER));

    track->setColor(mixxx::RgbColor::fromQVariant(
            getFieldVariant(index, ColumnCache::COLUMN_LIBRARYTABLE_COLOR)));

    return track;
}

bool RekordboxPlaylistModel::isColumnHiddenByDefault(int column) {
    if (column == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_BITRATE)) {
        return true;
    }
    return BaseSqlTableModel::isColumnHiddenByDefault(column);
}

bool RekordboxPlaylistModel::isColumnInternal(int column) {
    return column == fieldIndex(ColumnCache::COLUMN_REKORDBOX_ANALYZE_PATH) ||
            column == fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_KEY_ID) ||
            BaseExternalPlaylistModel::isColumnInternal(column);
}

RekordboxFeature::RekordboxFeature(
        Library* pLibrary,
        UserSettingsPointer pConfig)
        : BaseExternalLibraryFeature(pLibrary, pConfig, QStringLiteral("rekordbox")),
          m_pSidebarModel(make_parented<TreeItemModel>(this)) {
    m_writePool.setMaxThreadCount(1);
    if (mixxx::rekordbox::timingCategory().isInfoEnabled()) {
        auto* heartbeat = new QTimer(this);
        QElapsedTimer elapsed;
        elapsed.start();
        connect(heartbeat, &QTimer::timeout, this, [elapsed]() mutable {
            const auto gap = elapsed.restart();
            if (gap > 100) {
                qCInfo(mixxx::rekordbox::timingCategory) << "UI event loop gap" << gap << "ms";
            }
        });
        heartbeat->start(50);
    }
    QString tableName = kRekordboxLibraryTable;
    QString idColumn = LIBRARYTABLE_ID;
    QStringList columns = {
            LIBRARYTABLE_ID,
            LIBRARYTABLE_ARTIST,
            LIBRARYTABLE_TITLE,
            LIBRARYTABLE_ALBUM,
            LIBRARYTABLE_YEAR,
            LIBRARYTABLE_GENRE,
            LIBRARYTABLE_TRACKNUMBER,
            TRACKLOCATIONSTABLE_LOCATION,
            LIBRARYTABLE_COMMENT,
            LIBRARYTABLE_RATING,
            LIBRARYTABLE_DURATION,
            LIBRARYTABLE_BITRATE,
            LIBRARYTABLE_BPM,
            LIBRARYTABLE_KEY,
            LIBRARYTABLE_KEY_ID,
            LIBRARYTABLE_COLOR,
            REKORDBOX_ANALYZE_PATH};

    const QStringList searchColumns = {
            LIBRARYTABLE_ARTIST,
            LIBRARYTABLE_TITLE,
            LIBRARYTABLE_ALBUM,
            LIBRARYTABLE_GENRE,
            LIBRARYTABLE_TRACKNUMBER,
            TRACKLOCATIONSTABLE_LOCATION,
            LIBRARYTABLE_COMMENT};

    m_trackSource = QSharedPointer<BaseTrackCache>::create(
            m_pTrackCollection,
            tableName,
            std::move(idColumn),
            std::move(columns),
            std::move(searchColumns),
            false);
    m_pRekordboxPlaylistModel = make_parented<RekordboxPlaylistModel>(
            this, pLibrary->trackCollectionManager(), m_trackSource, pConfig);

    m_title = mixxx::rekordbox::configuredWriteTarget(true).path.isEmpty()
            ? tr("Rekordbox")
            : tr("Rekordbox [USB %1]").arg(mixxx::rekordbox::configuredWriteTarget(true).path.left(2));

    QSqlDatabase database = m_pTrackCollection->database();
    ScopedTransaction transaction(database);
    // Drop any leftover temporary Rekordbox database tables if they exist
    dropTable(database, kRekordboxPlaylistTracksTable);
    dropTable(database, kRekordboxPlaylistsTable);
    dropTable(database, kRekordboxLibraryTable);

    // Create new temporary Rekordbox database tables
    mixxx::rekordbox::createDeviceTables(database);
    transaction.commit();

    connect(&m_devicesFutureWatcher,
            &QFutureWatcher<QList<TreeItem*>>::finished,
            this,
            &RekordboxFeature::onRekordboxDevicesFound);
    connect(&m_tracksFutureWatcher,
            &QFutureWatcher<QString>::finished,
            this,
            &RekordboxFeature::onTracksFound);
    // initialize the model
    m_pSidebarModel->setRootItem(TreeItem::newRoot(this));
}

RekordboxFeature::~RekordboxFeature() {
    m_writePool.waitForDone();
    m_devicesFuture.waitForFinished();
    m_tracksFuture.waitForFinished();

    // Drop temporary Rekordbox database tables on shutdown
    QSqlDatabase database = m_pTrackCollection->database();
    ScopedTransaction transaction(database);
    dropTable(database, kRekordboxPlaylistTracksTable);
    dropTable(database, kRekordboxPlaylistsTable);
    dropTable(database, kRekordboxLibraryTable);
    transaction.commit();
}

void RekordboxFeature::bindLibraryWidget(WLibrary* pLibraryWidget,
        KeyboardEventFilter*) {
    parented_ptr<WLibraryTextBrowser> pEdit = make_parented<WLibraryTextBrowser>(pLibraryWidget);
    pEdit->setHtml(formatRootViewHtml());
    pEdit->setOpenLinks(false);
    connect(pEdit, &WLibraryTextBrowser::anchorClicked, this, &RekordboxFeature::htmlLinkClicked);
    pLibraryWidget->registerView("REKORDBOXHOME", pEdit);
}

void RekordboxFeature::addChildContextActions(QMenu* menu, const QModelIndex& index) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (!index.isValid() ||
            !m_pConfig->getValue(ConfigKey("[Library]", "EnableRekordboxCommentLab"), false)) {
        return;
    }
    auto* item = static_cast<TreeItem*>(index.internalPointer());
    if (!item || item->feature() != this || !item->parent()) {
        return;
    }
    auto* device = item;
    while (device->parent() && !device->parent()->isRoot()) {
        device = device->parent();
    }
    const auto data = item->getData().toList();
    const bool deviceRoot = item == device;
    if (!deviceRoot && data.size() != 4) {
        return;
    }
    const auto deviceData = device->getData().toList();
    if (deviceData.isEmpty()) {
        return;
    }
    const auto path = findRekordboxDatabasePath(deviceData[0].toString());
    if (!path.endsWith(QStringLiteral("/exportLibrary.db"), Qt::CaseInsensitive)) {
        return;
    }
    const auto id = deviceRoot ? quint32(0) : data[2].toUInt();
    if (!deviceRoot && id == 0) {
        return;
    }
    const bool allowWrites = m_pConfig->getValue(
            ConfigKey("[Library]", "EnableRekordboxUsbWrites"), false);
    const auto target = mixxx::rekordbox::playlistWriteTarget(path, allowWrites);
    mixxx::rekordbox::OneLibraryPlaylist expected{};
    expected.id = id;
    expected.folder = deviceRoot || data[3].toBool();
    expected.name = item->getLabel();
    if (!deviceRoot && item->parent() != device) {
        expected.parent = item->parent()->getData().toList().value(2).toUInt();
    }
    const QPersistentModelIndex selected(index);
    const auto addAction = [&](const QString& title, PlaylistAction operation) {
        auto* action = menu->addAction(title);
        action->setEnabled(!target.path.isEmpty());
        connect(action, &QAction::triggered, this, [this, selected, target, expected, operation] {
            if (selected.isValid()) {
                editDevicePlaylist(operation, target, expected);
            }
        });
    };
    if (expected.folder) {
        addAction(tr("New Playlist…"), PlaylistAction::Create);
    } else {
        addAction(tr("Rename Playlist…"), PlaylistAction::Rename);
        addAction(tr("Delete Playlist…"), PlaylistAction::Delete);
    }
    menu->addSeparator();
#else
    Q_UNUSED(menu);
    Q_UNUSED(index);
#endif
}

Qt::ItemFlags RekordboxFeature::playlistFlags(const QModelIndex& index) const {
    if (!editingEnabled()) {
        return {};
    }
    auto* item = static_cast<TreeItem*>(index.internalPointer());
    const auto data = item->getData().toList();
    if (data.size() == 4) {
        return data[3].toBool() ? Qt::ItemIsDropEnabled : Qt::ItemIsDragEnabled;
    }
    if (item->parent() && item->parent()->isRoot()) {
        return Qt::ItemIsDropEnabled;
    }
    return {};
}

bool RekordboxFeature::movePlaylist(const QModelIndex& source,
        const QModelIndex& parent, int row, bool apply) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (!playlistFlags(source).testFlag(Qt::ItemIsDragEnabled) ||
            !playlistFlags(parent).testFlag(Qt::ItemIsDropEnabled) ||
            m_tracksFuture.isRunning() || m_devicesFuture.isRunning()) {
        return false;
    }
    auto* from = static_cast<TreeItem*>(source.internalPointer());
    auto* to = static_cast<TreeItem*>(parent.internalPointer());
    const auto device = [](TreeItem* node) {
        while (!node->parent()->isRoot()) {
            node = node->parent();
        }
        return node;
    };
    auto* root = device(from);
    if (root != device(to) || row < -1 || row > to->childRows()) {
        return false;
    }
    const int before = row == -1 ? to->childRows() : row;
    if (from->parent() == to && (source.row() == before || source.row() + 1 == before)) {
        return false;
    }
    if (!apply) {
        return true;
    }
    const auto path = findRekordboxDatabasePath(root->getData().toList().value(0).toString());
    const auto target = mixxx::rekordbox::playlistWriteTarget(path, true);
    mixxx::rekordbox::OneLibraryPlaylist expected{};
    expected.id = from->getData().toList().value(2).toUInt();
    expected.name = from->getLabel();
    expected.parent = from->parent()->getData().toList().value(2).toUInt();
    const auto folder = to->getData().toList().value(2).toUInt();
    QTimer::singleShot(0, this, [this, target, expected, before, folder] {
        editDevicePlaylist(PlaylistAction::Move, target, expected, {}, before, folder);
    });
    return true;
#else
    Q_UNUSED(source);
    Q_UNUSED(parent);
    Q_UNUSED(row);
    Q_UNUSED(apply);
    return false;
#endif
}

bool RekordboxFeature::editingEnabled() const {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    return m_pConfig->getValue(ConfigKey("[Library]", "EnableRekordboxCommentLab"), false) &&
            m_pConfig->getValue(ConfigKey("[Library]", "EnableRekordboxUsbWrites"), false);
#else
    return false;
#endif
}

TrackModel::Capabilities RekordboxPlaylistModel::getCapabilities() const {
    auto caps = BaseExternalPlaylistModel::getCapabilities();
    const auto* feature = qobject_cast<RekordboxFeature*>(parent());
    if (feature && feature->editingEnabled()) {
        caps |= Capability::ReceiveDrops;
        if (feature->m_activePlaylistId && currentSearch().isEmpty()) {
            caps |= Capability::Reorder;
        }
    }
    return caps;
}

void RekordboxPlaylistModel::reorderTracks(const QList<int>& rows, int before) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    auto* feature = qobject_cast<RekordboxFeature*>(parent());
    if (!feature || !hasCapabilities(Capability::Reorder) || rows.isEmpty()) {
        return;
    }
    QModelIndexList indices;
    for (int row = 0; row < rowCount(); ++row) {
        if (getFieldVariant(index(row, 0), ColumnCache::COLUMN_PLAYLISTTRACKSTABLE_POSITION).toInt() != row + 1) {
            QMessageBox::information(QApplication::activeWindow(), tr("Reorder Playlist"),
                    tr("Sort by playlist position in ascending order before moving tracks."));
            return;
        }
    }
    for (const auto row : rows) {
        indices.append(index(row, 0));
    }
    const auto target = mixxx::rekordbox::playlistWriteTarget(feature->m_activeDevicePath, true);
    const auto tracks = feature->selectedTracks(indices);
    mixxx::rekordbox::OneLibraryPlaylist expected{};
    expected.id = feature->m_activePlaylistId;
    expected.parent = feature->m_activePlaylistParent;
    expected.name = feature->m_activePlaylistName;
    feature->editDevicePlaylist(RekordboxFeature::PlaylistAction::Reorder,
            target, expected, tracks, before < 0 ? rowCount() : before);
#else
    Q_UNUSED(rows);
    Q_UNUSED(before);
#endif
}

bool RekordboxFeature::dragMoveAcceptChild(const QModelIndex& index, const QList<QUrl>& urls) {
    auto* item = static_cast<TreeItem*>(index.internalPointer());
    if (!item || !editingEnabled() || urls.isEmpty() || m_tracksFuture.isRunning()) {
        return false;
    }
    const auto data = item->getData().toList();
    if (data.size() != 4 || data[3].toBool() || data[2].toUInt() == m_activePlaylistId) {
        return false;
    }
    while (item->parent() && !item->parent()->isRoot()) {
        item = item->parent();
    }
    return findRekordboxDatabasePath(item->getData().toList().value(0).toString()) == m_activeDevicePath &&
            !mixxx::rekordbox::playlistWriteTarget(m_activeDevicePath, true).path.isEmpty();
}

bool RekordboxFeature::dropAcceptChild(const QModelIndex& index,
        const QList<QUrl>& urls, QObject* source) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    auto* view = qobject_cast<QAbstractItemView*>(source);
    if (!view || view->model() != m_pRekordboxPlaylistModel.get() || !dragMoveAcceptChild(index, urls)) {
        return false;
    }
    const auto tracks = selectedTracks(view->selectionModel()->selectedRows());
    if (tracks.isEmpty() || tracks.size() != urls.size()) {
        return false;
    }
    for (int i = 0; i < tracks.size(); ++i) {
        if (!urls[i].isLocalFile() || QDir::fromNativeSeparators(urls[i].toLocalFile()) !=
                        QDir::fromNativeSeparators(tracks[i].location)) {
            return false;
        }
    }
    auto* item = static_cast<TreeItem*>(index.internalPointer());
    mixxx::rekordbox::OneLibraryPlaylist expected{};
    expected.id = item->getData().toList()[2].toUInt();
    expected.parent = item->parent()->getData().toList().value(2).toUInt();
    expected.name = item->getLabel();
    const auto target = mixxx::rekordbox::playlistWriteTarget(m_activeDevicePath, true);
    editDevicePlaylist(PlaylistAction::DropTracks, target, expected, tracks);
    return true;
#else
    Q_UNUSED(index);
    Q_UNUSED(urls);
    Q_UNUSED(source);
    return false;
#endif
}

QVector<RekordboxFeature::SelectedTrack> RekordboxFeature::selectedTracks(const QModelIndexList& indices) const {
    auto rows = indices;
    std::sort(rows.begin(), rows.end(), [](const QModelIndex& a, const QModelIndex& b) {
        return a.row() < b.row();
    });
    QVector<SelectedTrack> tracks;
    QSqlQuery query(m_pTrackCollection->database());
    query.prepare(QStringLiteral("SELECT rb_id,pdb_path,location FROM rekordbox_library WHERE id=?"));
    for (const auto& index : rows) {
        if (!index.isValid() || index.model() != m_pRekordboxPlaylistModel.get()) {
            return {};
        }
        const auto localId = m_pRekordboxPlaylistModel->BaseSqlTableModel::getTrackId(index);
        query.bindValue(0, localId.toVariant());
        if (!localId.isValid() || !query.exec() || !query.next() ||
                query.value(1).toString().compare(m_activeDevicePath, Qt::CaseInsensitive) != 0) {
            return {};
        }
        bool positionOk = false;
        const int position = m_pRekordboxPlaylistModel->getFieldVariant(
                index, ColumnCache::COLUMN_PLAYLISTTRACKSTABLE_POSITION).toInt(&positionOk);
        tracks.push_back({query.value(0).toUInt(), positionOk ? position : 0, query.value(2).toString()});
        query.finish();
    }
    return tracks;
}

void RekordboxFeature::addMembershipActions(QMenu* menu, const QModelIndexList& indices) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (indices.isEmpty() || !m_activeDevicePath.endsWith(QStringLiteral("/exportLibrary.db"), Qt::CaseInsensitive) ||
            !m_pConfig->getValue(ConfigKey("[Library]", "EnableRekordboxCommentLab"), false) ||
            !m_pConfig->getValue(ConfigKey("[Library]", "EnableRekordboxUsbWrites"), false)) {
        return;
    }
    const auto target = mixxx::rekordbox::playlistWriteTarget(m_activeDevicePath, true);
    if (target.path.isEmpty()) {
        return;
    }
    const auto tracks = selectedTracks(indices);
    if (tracks.isEmpty()) {
        return;
    }
    mixxx::rekordbox::OneLibraryPlaylist expected{};
    expected.id = m_activePlaylistId;
    expected.parent = m_activePlaylistParent;
    expected.name = m_activePlaylistName;
    auto* separator = menu->addSeparator();
    connect(menu, &QMenu::aboutToHide, separator, &QObject::deleteLater);
    const auto addAction = [&](const QString& title, PlaylistAction operation) {
        auto* action = menu->addAction(title);
        connect(menu, &QMenu::aboutToHide, action, &QObject::deleteLater);
        connect(action, &QAction::triggered, this, [this, operation, target, expected, tracks] {
            editDevicePlaylist(operation, target, expected, tracks);
        });
    };
    addAction(tr("Add to Rekordbox Playlist…"), PlaylistAction::AddTracks);
    if (expected.id) {
        addAction(tr("Remove from Rekordbox Playlist…"), PlaylistAction::RemoveTracks);
    }
#else
    Q_UNUSED(menu);
    Q_UNUSED(indices);
#endif
}

void RekordboxFeature::editDevicePlaylist(PlaylistAction action,
        const mixxx::rekordbox::WriteTarget& target,
        const mixxx::rekordbox::OneLibraryPlaylist& expected,
        const QVector<SelectedTrack>& tracks, int before, quint32 destinationFolder) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    auto* window = QApplication::activeWindow();
    const auto& path = target.path;
    if (target.path.isEmpty() || !target.matchesDevice || !target.readyToWrite ||
            m_devicesFuture.isRunning()) {
        QMessageBox::warning(window, tr("Playlist"),
                tr("Close rekordbox and wait for the device scan before editing."));
        return;
    }
    mixxx::FileInfo info(path);
    if (!Sandbox::askForAccess(&info)) {
        return;
    }
    QString name;
    if (action == PlaylistAction::Create || action == PlaylistAction::Rename) {
        bool accepted = false;
        name = QInputDialog::getText(window, action == PlaylistAction::Create ? tr("New Playlist") : tr("Rename Playlist"),
                tr("Playlist name"), QLineEdit::Normal,
                action == PlaylistAction::Rename ? expected.name : QString{}, &accepted);
        if (!accepted) {
            return;
        }
    }
    QueuedPlaylistEdit edit{action, target, expected, tracks, before, destinationFolder, name};
    if (m_pendingWrites || m_playlistWritePending || m_waitingForPlaylistRefresh || m_tracksFuture.isRunning() ||
            !m_playlistQueue.isEmpty()) {
        m_playlistQueue.enqueue(std::move(edit));
        emit featureTitleChanged(this);
        QTimer::singleShot(0, this, &RekordboxFeature::drainPlaylistQueue);
        return;
    }
    startPlaylistEdit(edit);
#else
    Q_UNUSED(action);
    Q_UNUSED(target);
    Q_UNUSED(expected);
    Q_UNUSED(tracks);
    Q_UNUSED(before);
    Q_UNUSED(destinationFolder);
#endif
}

void RekordboxFeature::drainPlaylistQueue() {
    if (m_pendingWrites || m_playlistWritePending || m_waitingForPlaylistRefresh || m_tracksFuture.isRunning() ||
            m_devicesFuture.isRunning() || m_playlistQueue.isEmpty()) {
        return;
    }
    const auto edit = m_playlistQueue.dequeue();
    emit featureTitleChanged(this);
    startPlaylistEdit(edit);
}

void RekordboxFeature::discardPlaylistQueue() {
    if (!m_playlistQueue.isEmpty()) {
        m_playlistQueue.clear();
        emit featureTitleChanged(this);
        QMessageBox::warning(nullptr, tr("Playlist"),
                tr("Queued playlist edits were canceled. Reload the device before retrying."));
    }
}

void RekordboxFeature::startPlaylistEdit(const QueuedPlaylistEdit& edit) {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    auto [action, target, expected, tracks, before, destinationFolder, requestedName] = edit;
    const auto path = target.path;
    auto* window = QApplication::activeWindow();
    QString name = requestedName;
    ++m_pendingWrites;
    emit featureTitleChanged(this);
    m_playlistWritePending = true;
    using Prepared = QPair<QByteArray, mixxx::rekordbox::OneLibraryContents>;
    auto* preparation = new QFutureWatcher<Prepared>(this);
    connect(preparation, &QFutureWatcher<Prepared>::finished, this,
            [this, preparation, action, target, expected, tracks, before, destinationFolder, name, path]() mutable {
        auto prepared = preparation->result();
        preparation->deleteLater();
        --m_pendingWrites;
        emit featureTitleChanged(this);
        bool scheduled = false;
        const auto cleanup = qScopeGuard([this, &scheduled] {
            if (!scheduled) {
                m_playlistWritePending = false;
                discardPlaylistQueue();
            }
        });
        auto* window = QApplication::activeWindow();
        const auto& original = prepared.first;
        const auto& contents = prepared.second;
        if (!contents.valid) {
            QMessageBox::warning(window, tr("Playlist"),
                    tr("The authorized USB database is unavailable. Close rekordbox and reload the device."));
            return;
        }
        mixxx::rekordbox::OneLibraryPlaylist current{};
        bool found = (action == PlaylistAction::Create && expected.id == 0 && contents.valid) ||
                action == PlaylistAction::AddTracks;
        for (const auto& item : contents.playlists) {
            if (item.id == expected.id && item.parent == expected.parent &&
                    item.name == expected.name && item.folder == expected.folder) {
                current = item;
                found = true;
                break;
            }
        }
        QVector<quint32> selectedIds;
        if (!tracks.isEmpty() || action == PlaylistAction::DropTracks || action == PlaylistAction::Reorder) {
            for (const auto& track : tracks) {
                selectedIds.push_back(track.id);
            }
        }
        if (action == PlaylistAction::AddTracks && contents.valid) {
            QMap<quint32, QString> paths;
            QMap<quint32, quint32> parents;
            for (const auto& item : contents.playlists) {
                parents.insert(item.id, item.parent);
                paths.insert(item.id, item.name);
            }
            for (const auto& item : contents.playlists) {
                if (item.folder) {
                    continue;
                }
                QSet<quint32> visited;
                auto parent = item.parent;
                while (parent && paths.contains(parent) && !visited.contains(parent)) {
                    visited.insert(parent);
                    paths[item.id].prepend(paths.value(parent) + QStringLiteral(" / "));
                    parent = parents.value(parent);
                }
            }
            QHash<QString, int> counts;
            for (const auto& label : paths) {
                ++counts[label];
            }
            QVector<mixxx::rekordbox::OneLibraryPlaylist> choices;
            QStringList labels;
            for (const auto& item : contents.playlists) {
                if (!item.folder) {
                    choices.push_back(item);
                    const auto label = paths.value(item.id);
                    labels.push_back(counts.value(label) > 1
                                    ? tr("%1 (ID %2)").arg(label).arg(item.id)
                                    : label);
                }
            }
            if (labels.isEmpty()) {
                QMessageBox::information(window, tr("Playlist"), tr("No playlists are available on this device."));
                return;
            }
            bool accepted = false;
            const auto label = QInputDialog::getItem(window, tr("Add to Rekordbox Playlist"),
                    tr("Playlist"), labels, 0, false, &accepted);
            const int choice = labels.indexOf(label);
            if (!accepted || choice < 0) {
                return;
            }
            current = choices[choice];
            name = current.name;
        }
        if (!found || !contents.valid) {
            QMessageBox::warning(window, tr("Playlist"), tr("The playlist changed. Reload the device."));
            return;
        }
        auto ordered = current.tracks.values();
        if (action == PlaylistAction::DropTracks || action == PlaylistAction::AddTracks) {
            name = current.name;
            ordered.append(selectedIds);
        } else if (action == PlaylistAction::Reorder || action == PlaylistAction::RemoveTracks) {
            QSet<int> positions;
            for (qsizetype i = 0; i < tracks.size(); ++i) {
                const int position = tracks[i].position;
                if (position < 1 || position > ordered.size() || positions.contains(position) ||
                        ordered[position - 1] != selectedIds[i]) {
                    QMessageBox::warning(window, tr("Playlist"), tr("The playlist changed. Reload the device."));
                    return;
                }
                positions.insert(position);
            }
            if (action == PlaylistAction::Reorder &&
                    (ordered.size() != m_pRekordboxPlaylistModel->rowCount() || before < 0 || before > ordered.size())) {
                return;
            }
            for (int i = ordered.size(); i > 0; --i) {
                if (positions.contains(i)) {
                    ordered.removeAt(i - 1);
                    if (i <= before) {
                        --before;
                    }
                }
            }
            if (action == PlaylistAction::Reorder) {
                for (const auto id : selectedIds) {
                    ordered.insert(before++, id);
                }
                if (ordered == current.tracks.values()) {
                    return;
                }
            }
            name = current.name;
        }
        QString message;
        const auto destination = QDir::toNativeSeparators(path);
        switch (action) {
        case PlaylistAction::Move:
        case PlaylistAction::Reorder:
        case PlaylistAction::DropTracks:
            break;
        case PlaylistAction::Create:
            message = tr("Create playlist “%1” on %2?").arg(name, destination);
            break;
        case PlaylistAction::Rename:
            message = tr("Rename “%1” to “%2” on %3?").arg(current.name, name, destination);
            break;
        case PlaylistAction::Delete:
            message = tr("Delete playlist “%1” from %2? Its audio files will remain on the device.")
                              .arg(current.name, destination);
            break;
        case PlaylistAction::AddTracks:
            message = tr("Add the selection to “%1” on %2? Selected tracks: %n", nullptr, tracks.size())
                              .arg(name, destination);
            break;
        case PlaylistAction::RemoveTracks:
            message = tr("Remove the selection from “%1” on %2? Selected tracks: %n. Audio files will stay on the device.",
                    nullptr, tracks.size()).arg(name, destination);
            break;
        }
        if (!message.isEmpty()) {
            QMessageBox confirm(QMessageBox::Question, tr("Playlist"), message,
                    QMessageBox::Yes | QMessageBox::Cancel, window);
            confirm.setTextFormat(Qt::PlainText);
            confirm.setDefaultButton(QMessageBox::Cancel);
            if (confirm.exec() != QMessageBox::Yes) {
                return;
            }
        }
        const auto directory = m_pConfig->getSettingsPath();
        if (!m_pConfig->getValue(ConfigKey("[Library]", "EnableRekordboxUsbWrites"), false)) {
            return;
        }
        ++m_pendingWrites;
        emit featureTitleChanged(this);
        m_playlistWritePending = true;
        using Result = QPair<bool, QString>;
        auto* watcher = new QFutureWatcher<Result>(this);
        const auto devicePath = path;
        const auto playlistId = current.id;
        const auto parentId = expected.id;
        connect(watcher, &QFutureWatcher<Result>::finished, this,
                [this, watcher, action, devicePath, playlistId, parentId, name, current] {
                    const auto result = watcher->result();
                    watcher->deleteLater();
                    --m_pendingWrites;
                    emit featureTitleChanged(this);
                    m_playlistWritePending = false;
                    if (!result.first) {
                        discardPlaylistQueue();
                        QMessageBox::warning(nullptr, tr("Playlist"),
                                result.second.isEmpty() ? tr("Could not save the playlist.") : result.second);
                    } else {
                        if (action == PlaylistAction::Rename) {
                            for (auto& queued : m_playlistQueue) {
                                if (queued.target.path == devicePath && queued.expected.id == playlistId &&
                                        queued.expected.name == current.name) {
                                    queued.expected.name = name;
                                }
                            }
                        }
                        if (action == PlaylistAction::Create) {
                            refreshDevice(devicePath, 0, parentId, name);
                        } else {
                            refreshDevice(devicePath, action == PlaylistAction::Delete ? 0 : playlistId);
                        }
                        QTimer::singleShot(0, this, &RekordboxFeature::drainPlaylistQueue);
                    }
                });
        scheduled = true;
        watcher->setFuture(QtConcurrent::run(&m_writePool,
                [target, original, directory, action, expected, current, name, ordered, destinationFolder, before]() -> Result {
                    using namespace mixxx::rekordbox;
                    QByteArray edited;
                    switch (action) {
                    case PlaylistAction::Create:
                        if (expected.folder) {
                            edited = createOneLibraryPlaylist(original, expected.id, name);
                        }
                        break;
                    case PlaylistAction::Rename:
                        if (!current.folder) {
                            edited = renameOneLibraryPlaylist(original, current.id, current.name, name);
                        }
                        break;
                    case PlaylistAction::Delete:
                        if (!current.folder) {
                            edited = removeOneLibraryPlaylist(original, current);
                        }
                        break;
                    case PlaylistAction::Move:
                        edited = moveOneLibraryPlaylist(original, current, destinationFolder, before);
                        break;
                    case PlaylistAction::DropTracks:
                    case PlaylistAction::AddTracks:
                    case PlaylistAction::Reorder:
                    case PlaylistAction::RemoveTracks:
                        edited = setOneLibraryPlaylistTracks(original, current.id, current.tracks, ordered);
                        break;
                    }
                    if (edited.isEmpty()) {
                        return {false, QObject::tr("Could not update the playlist. Check the name and reload the device.")};
                    }
                    QString error;
                    const bool saved = savePlaylistChanges(target, original, edited, directory, &error);
                    return {saved, error};
                }));
    });
    preparation->setFuture(QtConcurrent::run(&m_writePool, [target, path, tracks, action]() -> Prepared {
        QFile file(path);
        if (!target.matchesDevice || !target.matchesDevice() ||
                !target.readyToWrite || !target.readyToWrite() ||
                mixxx::rekordbox::hasOneLibrarySidecars(path) ||
                !file.open(QIODevice::ReadOnly) || file.size() > 256 * 1024 * 1024) {
            return {};
        }
        const auto original = file.readAll();
        if (file.error() != QFileDevice::NoError || original.size() != file.size() ||
                mixxx::rekordbox::hasOneLibrarySidecars(path)) {
            return {};
        }
        file.close();
        auto contents = mixxx::rekordbox::readOneLibrary(original);
        if (!contents.valid) {
            return {};
        }
        if (!tracks.isEmpty() || action == PlaylistAction::DropTracks || action == PlaylistAction::Reorder) {
            QDir device(QFileInfo(path).absolutePath());
            if (tracks.isEmpty() || !device.cdUp() || !device.cdUp()) {
                return {};
            }
            QHash<quint32, QString> sourcePaths;
            for (const auto& item : contents.tracks) {
                sourcePaths.insert(item.id, item.path);
            }
            for (const auto& track : tracks) {
                const auto location = mixxx::rekordbox::resolveOneLibraryPath(device, sourcePaths.value(track.id));
                if (location.isEmpty() ||
                        location.compare(QDir::fromNativeSeparators(track.location), Qt::CaseInsensitive) != 0) {
                    return {};
                }
            }
        }
        return {original, contents};
    }));
#else
    Q_UNUSED(edit);
#endif
}

void RekordboxFeature::refreshDevice(const QString& path, quint32 playlistId,
        quint32 parentId, const QString& createdName) {
    const mixxx::rekordbox::ScopedTiming timing("device UI refresh scheduling");
    auto* root = m_pSidebarModel->getRootItem();
    for (int i = 0; i < root->childRows(); ++i) {
        auto* child = root->child(i);
        auto data = child->getData().toList();
        const auto device = data.value(0).toString();
        if (findRekordboxDatabasePath(device).compare(path, Qt::CaseInsensitive) != 0) {
            continue;
        }
        auto db = m_pTrackCollection->database();
        clearLastRightClickedIndex();
        clearDeviceTables(db, child);
        data[1] = IS_RECORDBOX_DEVICE;
        std::vector<std::unique_ptr<TreeItem>> replacement;
        replacement.push_back(std::make_unique<TreeItem>(child->getLabel(), data));
        m_pSidebarModel->removeRows(i, 1);
        m_pSidebarModel->insertTreeItemRows(std::move(replacement), i);
        const QPersistentModelIndex deviceIndex(m_pSidebarModel->index(i, 0));
        m_waitingForPlaylistRefresh = true;
        const auto generation = m_trackScanGeneration;
        selectAndActivate(deviceIndex);
        if (m_trackScanGeneration == generation) {
            m_waitingForPlaylistRefresh = false;
            discardPlaylistQueue();
        }
        if ((playlistId || !createdName.isEmpty()) && m_tracksFutureWatcher.isStarted()) {
            connect(&m_tracksFutureWatcher, &QFutureWatcher<QString>::finished, this,
                    [this, deviceIndex, device, playlistId, parentId, createdName] {
                        if (!deviceIndex.isValid() || m_tracksFuture.isCanceled() ||
                                m_tracksFuture.resultCount() == 0 || m_tracksFuture.result() != device) {
                            return;
                        }
                        QModelIndexList pending{deviceIndex};
                        while (!pending.isEmpty()) {
                            const auto parent = pending.takeLast();
                            const auto folderId = parent.data(TreeItemModel::kDataRole).toList().value(2).toUInt();
                            for (int row = 0; row < m_pSidebarModel->rowCount(parent); ++row) {
                                const auto index = m_pSidebarModel->index(row, 0, parent);
                                const auto node = index.data(TreeItemModel::kDataRole).toList();
                                if (node.value(3).toBool()) {
                                    pending.append(index);
                                } else if (playlistId ? node.value(2).toUInt() == playlistId
                                                      : folderId == parentId && index.data().toString() == createdName) {
                                    selectAndActivate(index);
                                    return;
                                }
                            }
                        }
                    }, Qt::SingleShotConnection);
        }
        return;
    }
    discardPlaylistQueue();
    activate();
}

void RekordboxFeature::htmlLinkClicked(const QUrl& link) {
    if (QString(link.path()) == "refresh") {
        activate();
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    } else if (link.path() == QStringLiteral("references")) {
        auto* window = QApplication::activeWindow();
        if (!m_pConfig->getValue(ConfigKey("[Library]", "EnableRekordboxCommentLab"), false)) {
            QMessageBox::information(window, tr("Rekordbox"),
                    tr("Enable experimental Rekordbox editing in Library preferences first."));
            return;
        }
        if (m_pendingWrites || m_tracksFuture.isRunning() || m_devicesFuture.isRunning()) {
            QMessageBox::information(window, tr("Rekordbox"),
                    tr("Wait for the device scan to finish and try again."));
            return;
        }
        const bool allowWrites = m_pConfig->getValue(
                ConfigKey("[Library]", "EnableRekordboxUsbWrites"), false);
        auto path = mixxx::rekordbox::configuredWriteTarget(allowWrites).path;
        if (path.isEmpty()) {
            path = QFileDialog::getOpenFileName(window, tr("Select a OneLibrary export or local copy"),
                    QDir(m_pConfig->getSettingsPath()).filePath(QStringLiteral("rekordbox-copies")),
                    tr("OneLibrary databases (*.db)"));
        }
        if (path.isEmpty()) {
            return;
        }
        path = QDir::cleanPath(path);
        const auto target = mixxx::rekordbox::playlistWriteTarget(path, allowWrites);
        reviewLegacyMetadata(target);
#endif
    } else {
        qDebug() << "Unknown link clicked" << link;
    }
}

std::unique_ptr<BaseSqlTableModel>
RekordboxFeature::createPlaylistModelForPlaylist(const QVariant& data) {
    VERIFY_OR_DEBUG_ASSERT(data.canConvert<QVariantList>()) {
        return {};
    }
    QVariantList playlists = data.toList();
    VERIFY_OR_DEBUG_ASSERT(playlists.size() > 0) {
        return {};
    }
    auto pModel = std::make_unique<RekordboxPlaylistModel>(
            this, m_pLibrary->trackCollectionManager(), m_trackSource, m_pConfig);
    pModel->setPlaylist(playlists.at(0).toString());
    return pModel;
}

QVariant RekordboxFeature::title() {
    const auto pending = m_pendingWrites + m_playlistQueue.size();
    return pending ? tr("%1 · %2 pending").arg(m_title).arg(pending) : m_title;
}

bool RekordboxFeature::isSupported() {
    return true;
}

TreeItemModel* RekordboxFeature::sidebarModel() const {
    return m_pSidebarModel;
}

QString RekordboxFeature::formatRootViewHtml() const {
    QString title = tr("Rekordbox");
    QString summary = tr(
            "Reads databases exported for Pioneer CDJ / XDJ players using "
            "the Rekordbox Export mode.<br/>"
            "Rekordbox can only export to USB or SD devices with a FAT or "
            "HFS file system.<br/>"
            "Mixxx can read a database from any device that contains the "
            "database folders (<tt>PIONEER</tt> and <tt>Contents</tt>).<br/>"
            "Not supported are Rekordbox databases that have been moved to "
            "an external device via<br/>"
            "<i>Preferences > Advanced > Database management</i>.<br/>"
            "<br/>"
            "The following data is read:");

    QStringList items;

    items
            << tr("Folders")
            << tr("Playlists")
            << tr("Beatgrids")
            << tr("Hot cues")
            << tr("Memory cues")
            << tr("Loops (only the first loop is currently usable in Mixxx)");

    QString html;
    QString refreshLink = tr("Check for attached Rekordbox USB / SD devices (refresh)");
    html.append(QString("<h2>%1</h2>").arg(title));
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    html.append(QStringLiteral("<p><a style=\"color:#0496FF;\" href=\"references\">%1</a></p>")
                        .arg(tr("Review legacy artist, album and genre differences…")));
#endif
    html.append(QString("<p>%1</p>").arg(summary));
    html.append(QString("<ul>"));
    for (const auto& item : std::as_const(items)) {
        html.append(QString("<li>%1</li>").arg(item));
    }
    html.append(QString("</ul>"));

    //Colorize links in lighter blue, instead of QT default dark blue.
    //Links are still different from regular text, but readable on dark/light backgrounds.
    //https://github.com/mixxxdj/mixxx/issues/9103
    html.append(QString("<a style=\"color:#0496FF;\" href=\"refresh\">%1</a>")
                        .arg(refreshLink));
    return html;
}

void RekordboxFeature::refreshLibraryModels() {
}

void RekordboxFeature::activate() {
    qDebug() << "RekordboxFeature::activate()";

    // Let a worker thread do the XML parsing
    if (m_pendingWrites) {
        return;
    }
    m_devicesFuture = QtConcurrent::run(findRekordboxDevices);
    m_devicesFutureWatcher.setFuture(m_devicesFuture);
    m_title = tr("(loading) Rekordbox");
    //calls a slot in the sidebar model such that 'Rekordbox (isLoading)' is displayed.
    emit featureIsLoading(this, true);

    emit enableCoverArtDisplay(true);
    emit switchToView("REKORDBOXHOME");
    emit disableSearch();
}

void RekordboxFeature::activateChild(const QModelIndex& index) {
    if (!index.isValid()) {
        return;
    }

    //access underlying TreeItem object
    TreeItem* item = static_cast<TreeItem*>(index.internalPointer());
    if (!(item && item->getData().isValid())) {
        return;
    }
    auto* device = item;
    while (device->parent() && !device->parent()->isRoot()) {
        device = device->parent();
    }
    const auto nodeData = item->getData().toList();
    m_activeDevicePath = findRekordboxDatabasePath(device->getData().toList().value(0).toString());
    m_activePlaylistId = item != device && nodeData.size() == 4 && !nodeData[3].toBool()
            ? nodeData[2].toUInt() : 0;
    m_activePlaylistParent = item->parent() != device && item != device
            ? item->parent()->getData().toList().value(2).toUInt() : 0;
    m_activePlaylistName = m_activePlaylistId ? item->getLabel() : QString{};

    // TreeItem list data holds 2 values in a QList and have different meanings.
    // If the 2nd QList element IS_RECORDBOX_DEVICE, the 1st element is the
    // filesystem device path, and the parseDeviceDB concurrent thread to parse
    // the Rekcordbox database is initiated. If the 2nd element is
    // IS_NOT_RECORDBOX_DEVICE, the 1st element is the playlist path and it is
    // activated.
    QList<QVariant> data = item->getData().toList();
    QString playlist = data[0].toString();
    bool doParseDeviceDB = data[1].toString() == IS_RECORDBOX_DEVICE;

    qDebug() << "RekordboxFeature::activateChild " << item->getLabel()
             << " playlist: " << playlist << " doParseDeviceDB: " << doParseDeviceDB;

    if (doParseDeviceDB) {
        if (m_pendingWrites) {
            return;
        }
        qDebug() << "Parse Rekordbox Device DB: " << playlist;

        // parseDeviceDB() runs on a worker thread, which must not show the
        // sandbox permission dialogs, so ask for access here. Ask for the
        // whole device (playlist holds its path): that also covers the ANLZ
        // files and the tracks, so loading a track from it doesn't ask again.
        mixxx::FileInfo deviceInfo(playlist);
        if (!Sandbox::askForAccess(&deviceInfo)) {
            return;
        }

        // Let a worker thread do the XML parsing
        ++m_trackScanGeneration;
        m_tracksFuture = QtConcurrent::run(parseDeviceDB, static_cast<Library*>(parent())->dbConnectionPool(), item);
        m_tracksFutureWatcher.setFuture(m_tracksFuture);

        // This device is now a playlist element, future activations should treat is
        // as such
        data[1] = QVariant(IS_NOT_RECORDBOX_DEVICE);
        item->setData(QVariant(data));
    } else {
        qDebug() << "Activate Rekordbox Playlist: " << playlist;
        m_pRekordboxPlaylistModel->setPlaylist(playlist);
        emit showTrackModel(m_pRekordboxPlaylistModel);
    }
}

void RekordboxFeature::onRekordboxDevicesFound() {
    const QList<TreeItem*> result = m_devicesFuture.result();
    auto foundDevices = std::vector<std::unique_ptr<TreeItem>>(result.cbegin(), result.cend());

    clearLastRightClickedIndex();

    TreeItem* root = m_pSidebarModel->getRootItem();
    QSqlDatabase database = m_pTrackCollection->database();

    if (foundDevices.size() == 0) {
        // No Rekordbox devices found
        ScopedTransaction transaction(database);

        dropTable(database, kRekordboxPlaylistTracksTable);
        dropTable(database, kRekordboxPlaylistsTable);
        dropTable(database, kRekordboxLibraryTable);

        // Create new temporary Rekordbox database tables
        mixxx::rekordbox::createDeviceTables(database);

        transaction.commit();

        if (root->childRows() > 0) {
            // Devices have since been unmounted
            m_pSidebarModel->removeRows(0, root->childRows());
        }
    } else {
        for (int deviceIndex = 0; deviceIndex < root->childRows(); deviceIndex++) {
            TreeItem* child = root->child(deviceIndex);
            bool removeChild = true;

            for (const auto& pDeviceFound : foundDevices) {
                if (pDeviceFound->getLabel() == child->getLabel()) {
                    removeChild = false;
                    break;
                }
            }

            if (removeChild) {
                // Device has since been unmounted, cleanup DB
                clearDeviceTables(database, child);

                m_pSidebarModel->removeRows(deviceIndex, 1);
            }
        }

        std::vector<std::unique_ptr<TreeItem>> childrenToAdd;

        for (auto&& pDeviceFound : foundDevices) {
            bool addNewChild = true;
            for (int deviceIndex = 0; deviceIndex < root->childRows(); deviceIndex++) {
                TreeItem* child = root->child(deviceIndex);

                if (pDeviceFound->getLabel() == child->getLabel()) {
                    // This device already exists in the TreeModel, don't add or parse is again
                    addNewChild = false;
                }
            }

            if (addNewChild) {
                childrenToAdd.push_back(std::move(pDeviceFound));
            }
        }

        if (!childrenToAdd.empty()) {
            m_pSidebarModel->insertTreeItemRows(std::move(childrenToAdd), 0);
        }
    }

    // calls a slot in the sidebarmodel such that 'isLoading' is removed from the feature title.
    m_title = mixxx::rekordbox::configuredWriteTarget(true).path.isEmpty()
            ? tr("Rekordbox")
            : tr("Rekordbox [USB %1]").arg(mixxx::rekordbox::configuredWriteTarget(true).path.left(2));
    emit featureLoadingFinished(this);
}

void RekordboxFeature::onTracksFound() {
    const mixxx::rekordbox::ScopedTiming timing("device import UI refresh");
    const auto resumeQueue = qScopeGuard([this] {
        m_waitingForPlaylistRefresh = false;
        QTimer::singleShot(0, this, &RekordboxFeature::drainPlaylistQueue);
    });
    qDebug() << "onTracksFound";
    m_pSidebarModel->triggerRepaint();

    QString devicePlaylist;
    try {
        devicePlaylist = m_tracksFuture.result();
    } catch (const std::exception& e) {
        qWarning() << "Failed to load Rekordbox database:" << e.what();
        return;
    }

    qDebug() << "Show Rekordbox Device Playlist: " << devicePlaylist;

    m_activePlaylistId = 0;
    m_activePlaylistParent = 0;
    m_activePlaylistName.clear();
    m_activeDevicePath = devicePlaylist.isEmpty() ? QString{} : findRekordboxDatabasePath(devicePlaylist);
    if (devicePlaylist.isEmpty()) {
        return;
    }
    m_pRekordboxPlaylistModel->setPlaylist(devicePlaylist);
    emit showTrackModel(m_pRekordboxPlaylistModel);
}
