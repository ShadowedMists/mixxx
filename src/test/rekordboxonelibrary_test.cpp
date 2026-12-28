#include "library/rekordbox/onelibrary.h"
#include "library/rekordbox/onelibrarycodec.h"
#include "library/rekordbox/commentlab.h"

#include <gtest/gtest.h>
#include <QDir>
#include <QFile>
#include <QLockFile>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include <QtEndian>
#include "test/rekordboxonelibrary_fixture.h"

namespace {
using namespace mixxx::rekordbox;
using mixxx::rekordbox::test::exampleOneLibrary;

QByteArray legacyMoveFixture() {
    QByteArray bytes(4 * 4096, 0);
    const auto put16 = [&](int pos, quint16 value) { qToLittleEndian(value, bytes.data() + pos); };
    const auto put32 = [&](int pos, quint32 value) { qToLittleEndian(value, bytes.data() + pos); };
    const auto putString = [&](int pos, const QByteArray& value) {
        bytes[pos] = char(2 * (value.size() + 1) + 1);
        bytes.replace(pos + 1, value.size(), value);
    };
    put32(4, 4096);
    put32(8, 3);
    for (int i = 1; i <= 3; ++i) {
        const int type = i == 1 ? 0 : i == 2 ? 2 : 3;
        const int table = 28 + (i - 1) * 16;
        const int page = i * 4096;
        put32(table, type);
        put32(table + 8, i);
        put32(table + 12, i);
        put32(page + 4, i);
        put32(page + 8, type);
        put32(page + 24, 1 | (1 << 13));
        put16(page + 30, 1024);
        put16(page + 4092, 1);
        const int row = page + 40;
        if (i == 1) {
            put32(row + 72, 1);
            put32(row + 0x44, 1);
            put32(row + 0x40, 1);
            int pos = 136;
            for (int field = 0; field <= 20; ++field) {
                put16(row + 94 + field * 2, pos);
                const QByteArray value = field == 17 ? "First"
                        : field == 19 ? "first.mp3"
                        : field == 20 ? "/Contents/New artist/Shared album/first.mp3" : "";
                putString(row + pos, value);
                pos += 1 + value.size();
            }
        } else if (i == 2) {
            put32(row + 4, 1);
            bytes[row + 8] = 3;
            bytes[row + 9] = 10;
            putString(row + 10, "New artist");
        } else {
            put32(row + 12, 1);
            bytes[row + 20] = 3;
            bytes[row + 21] = 22;
            putString(row + 22, "Shared album");
        }
    }
    return bytes;
}

TEST(RekordboxLegacy, ShorterPathPreservesUnusedTrailingBytes) {
    auto legacy = legacyMoveFixture();
    const int row = 4096 + 40;
    const auto offset = qFromLittleEndian<quint16>(legacy.constData() + row + 134);
    const auto pos = row + offset;
    const auto size = quint8(legacy.at(pos)) >> 1;
    legacy[pos + size] = 'x';
    const auto previous = QStringLiteral("/Contents/New artist/Shared album/first.mp3");
    const auto next = QStringLiteral("/Contents/D'Angelo/Shared album/first.mp3");
    const auto edited = editLegacyMediaPath(legacy, 1, previous, next);
    ASSERT_FALSE(edited.isEmpty());
    EXPECT_EQ(legacyMediaPath(edited, 1), next);
    EXPECT_EQ(edited.at(pos + size), 'x');
    EXPECT_TRUE(editLegacyMediaPath(legacy, 1, previous,
            QStringLiteral("/Contents/Longer artist name/Shared album/first.mp3")).isEmpty());
}

TEST(RekordboxOneLibrary, PairedLegacyMovesWithInternationalNamesAndRollback) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QDir root(dir.path());
    ASSERT_TRUE(root.mkpath(QStringLiteral("PIONEER/rekordbox")));
    ASSERT_TRUE(root.mkpath(QStringLiteral("Contents/New artist/Shared album")));
    const auto sourcePath = root.filePath(QStringLiteral("PIONEER/rekordbox/exportLibrary.db"));
    const auto legacyPath = root.filePath(QStringLiteral("PIONEER/rekordbox/export.pdb"));
    const auto oldFile = root.filePath(QStringLiteral("Contents/New artist/Shared album/first.mp3"));
    const auto writeFile = [](const QString& path, const QByteArray& data) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    };
    const auto readFile = [](const QString& path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    auto modern = exampleOneLibrary(root.filePath(QStringLiteral("fixture.sqlite")));
    modern = editOneLibrary(modern, 1, QStringLiteral("artist"), QStringLiteral("Shared artist"),
            QStringLiteral("New artist"), QStringLiteral("/Contents/first.mp3"),
            QStringLiteral("/Contents/New artist/Shared album/first.mp3"));
    ASSERT_FALSE(modern.isEmpty());
    const auto legacy = legacyMoveFixture();
    ASSERT_EQ(legacyMediaPath(legacy, 1), QStringLiteral("/Contents/New artist/Shared album/first.mp3"));
    ASSERT_TRUE(writeFile(sourcePath, modern));
    ASSERT_TRUE(writeFile(legacyPath, legacy));
    ASSERT_TRUE(writeFile(oldFile, "audio"));
    const auto connection = QUuid::createUuid().toString();
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TABLE rekordbox_library("
                "id INTEGER PRIMARY KEY,rb_id INTEGER,title TEXT,album TEXT,pdb_path TEXT,location TEXT,artist TEXT)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library VALUES(1,1,'First','Shared album',?,?,'New artist')"));
        query.addBindValue(sourcePath);
        query.addBindValue(oldFile);
        ASSERT_TRUE(query.exec());
        query.finish();
        WriteTarget target{sourcePath, [] { return true; }, [] { return true; }, false, true};
        QString error;
        const auto album = QString::fromUtf8("Été & 東京");
        const auto artist = QString::fromUtf8("Björk & Co.");
        const auto save = [&](ReferenceField field, const QString& previous, const QString& value) {
            return saveInlineReference(db, 1, field, previous, value,
                    root.filePath(QStringLiteral("settings")), true, target, &error);
        };
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TRIGGER reject_move BEFORE UPDATE ON rekordbox_library "
                "BEGIN SELECT RAISE(ABORT, 'test failure'); END")));
        EXPECT_TRUE(save(ReferenceField::Album, QStringLiteral("Shared album"), album).isEmpty());
        EXPECT_EQ(readFile(sourcePath), modern);
        EXPECT_EQ(readFile(legacyPath), legacy);
        EXPECT_EQ(readFile(oldFile), QByteArray("audio"));
        ASSERT_TRUE(query.exec(QStringLiteral("DROP TRIGGER reject_move")));
        ASSERT_EQ(save(ReferenceField::Album, QStringLiteral("Shared album"), album), sourcePath)
                << error.toStdString();
        ASSERT_EQ(save(ReferenceField::Artist, QStringLiteral("New artist"), artist), sourcePath)
                << error.toStdString();
        const QString expected = QStringLiteral("/Contents/Björk & Co/") + album + QStringLiteral("/first.mp3");
        const auto actualLegacy = legacyMediaPath(readFile(legacyPath), 1);
        EXPECT_TRUE(actualLegacy == expected) << actualLegacy.toUtf8().constData()
                                             << " (" << actualLegacy.size() << ") expected "
                                             << expected.toUtf8().constData() << " (" << expected.size() << ")";
        const auto contents = readOneLibrary(readFile(sourcePath));
        ASSERT_TRUE(contents.valid);
        EXPECT_TRUE(contents.tracks[0].path == expected) << contents.tracks[0].path.toUtf8().constData()
                << " (" << contents.tracks[0].path.size() << ") expected "
                << expected.toUtf8().constData() << " (" << expected.size() << ")";
        EXPECT_EQ(contents.tracks[0].artist, artist);
        EXPECT_EQ(contents.tracks[0].album, album);
        EXPECT_EQ(readFile(root.filePath(expected.mid(1))), QByteArray("audio"));
        EXPECT_FALSE(QFileInfo::exists(oldFile));
    }
    QSqlDatabase::removeDatabase(connection);
}

TEST(RekordboxLegacy, MovesAlbumWithInternationalName) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QDir root(dir.path());
    ASSERT_TRUE(root.mkpath(QStringLiteral("PIONEER/rekordbox")));
    ASSERT_TRUE(root.mkpath(QStringLiteral("Contents/New artist/Shared album")));
    const auto sourcePath = root.filePath(QStringLiteral("PIONEER/rekordbox/export.pdb"));
    const auto oldFile = root.filePath(QStringLiteral("Contents/New artist/Shared album/first.mp3"));
    const auto writeFile = [](const QString& path, const QByteArray& data) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    };
    ASSERT_TRUE(writeFile(sourcePath, legacyMoveFixture()));
    ASSERT_TRUE(writeFile(oldFile, "audio"));
    const auto connection = QUuid::createUuid().toString();
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TABLE rekordbox_library("
                "id INTEGER PRIMARY KEY,rb_id INTEGER,title TEXT,album TEXT,pdb_path TEXT,location TEXT)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library VALUES(1,1,'First','Shared album',?,?)"));
        query.addBindValue(sourcePath);
        query.addBindValue(oldFile);
        ASSERT_TRUE(query.exec());
        query.finish();
        WriteTarget target{sourcePath, [] { return true; }, [] { return true; }, false, true};
        QString error;
        const auto album = QString::fromUtf8("Música & 東京");
        ASSERT_EQ(saveInlineReference(db, 1, ReferenceField::Album, QStringLiteral("Shared album"), album,
                          root.filePath(QStringLiteral("settings")), true, target, &error),
                sourcePath) << error.toStdString();
        QFile file(sourcePath);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        const QString expected = QStringLiteral("/Contents/New artist/") + album + QStringLiteral("/first.mp3");
        EXPECT_EQ(legacyMediaPath(file.readAll(), 1), expected);
        EXPECT_TRUE(QFileInfo::exists(root.filePath(expected.mid(1))));
        EXPECT_FALSE(QFileInfo::exists(oldFile));
    }
    QSqlDatabase::removeDatabase(connection);
}

TEST(RekordboxOneLibrary, MovesMediaWithArtistAndAlbumEdits) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QDir root(dir.path());
    ASSERT_TRUE(root.mkpath(QStringLiteral("PIONEER/rekordbox")));
    ASSERT_TRUE(root.mkpath(QStringLiteral("Contents/New artist/Shared album")));
    auto bytes = exampleOneLibrary(root.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(bytes.isEmpty());
    bytes = editOneLibrary(bytes, 1, QStringLiteral("artist"), QStringLiteral("Shared artist"),
            QStringLiteral("New artist"), QStringLiteral("/Contents/first.mp3"),
            QStringLiteral("/Contents/New artist/Shared album/first.mp3"));
    ASSERT_FALSE(bytes.isEmpty());
    const auto sourcePath = root.filePath(QStringLiteral("PIONEER/rekordbox/exportLibrary.db"));
    const auto oldFile = root.filePath(QStringLiteral("Contents/New artist/Shared album/first.mp3"));
    const auto newFile = root.filePath(QStringLiteral("Contents/New artist/Other album/first.mp3"));
    const auto writeFile = [](const QString& path, const QByteArray& data) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    };
    ASSERT_TRUE(writeFile(sourcePath, bytes));
    ASSERT_TRUE(writeFile(oldFile, QByteArray("audio")));
    const auto connection = QUuid::createUuid().toString();
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TABLE rekordbox_library("
                "id INTEGER PRIMARY KEY,rb_id INTEGER,title TEXT,album TEXT,pdb_path TEXT,location TEXT,artist TEXT)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library VALUES(1,1,'First','Shared album',?,?,'New artist')"));
        query.addBindValue(sourcePath);
        query.addBindValue(oldFile);
        ASSERT_TRUE(query.exec());
        query.finish();
        WriteTarget target{sourcePath, [] { return true; }, [] { return true; }, false, true};
        QString error;
        const auto save = [&] {
            return saveInlineReference(db, 1, ReferenceField::Album, QStringLiteral("Shared album"),
                    QStringLiteral("Other album"), root.filePath(QStringLiteral("settings")), true, target, &error);
        };
        ASSERT_TRUE(root.mkpath(QStringLiteral("Contents/New artist/Other album")));
        ASSERT_TRUE(writeFile(newFile, QByteArray("existing")));
        EXPECT_TRUE(save().isEmpty());
        EXPECT_TRUE(QFileInfo::exists(oldFile));
        ASSERT_TRUE(QFile::remove(newFile));
        ASSERT_EQ(save(), sourcePath) << error.toStdString();
        EXPECT_FALSE(QFileInfo::exists(oldFile));
        QFile audio(newFile);
        ASSERT_TRUE(audio.open(QIODevice::ReadOnly));
        EXPECT_EQ(audio.readAll(), QByteArray("audio"));
        QFile source(sourcePath);
        ASSERT_TRUE(source.open(QIODevice::ReadOnly));
        const auto contents = readOneLibrary(source.readAll());
        ASSERT_TRUE(contents.valid);
        EXPECT_EQ(contents.tracks[0].path, QStringLiteral("/Contents/New artist/Other album/first.mp3"));
        EXPECT_EQ(contents.tracks[0].album, QStringLiteral("Other album"));
        EXPECT_EQ(contents.tracks[1].path, QStringLiteral("/Contents/second.mp3"));
        EXPECT_EQ(contents.playlists[1].tracks.value(1), 1u);
        ASSERT_TRUE(query.exec(QStringLiteral("SELECT location FROM rekordbox_library WHERE id=1")));
        ASSERT_TRUE(query.next());
        EXPECT_EQ(query.value(0).toString(), newFile);
        query.finish();
        audio.close();
        source.close();
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TRIGGER reject_move BEFORE UPDATE ON rekordbox_library "
                "BEGIN SELECT RAISE(ABORT, 'test failure'); END")));
        EXPECT_TRUE(saveInlineReference(db, 1, ReferenceField::Artist, QStringLiteral("New artist"),
                            QStringLiteral("Another artist"), root.filePath(QStringLiteral("settings")),
                            true, target, &error)
                            .isEmpty());
        EXPECT_TRUE(QFileInfo::exists(newFile));
        EXPECT_FALSE(QFileInfo::exists(root.filePath(QStringLiteral("Contents/Another artist/Other album/first.mp3"))));
        ASSERT_TRUE(source.open(QIODevice::ReadOnly));
        const auto restored = readOneLibrary(source.readAll());
        ASSERT_TRUE(restored.valid);
        EXPECT_EQ(restored.tracks[0].path, QStringLiteral("/Contents/New artist/Other album/first.mp3"));
        source.close();
        ASSERT_TRUE(query.exec(QStringLiteral("DROP TRIGGER reject_move")));
        ASSERT_EQ(saveInlineReference(db, 1, ReferenceField::Artist, QStringLiteral("New artist"),
                          QStringLiteral("Another artist"), root.filePath(QStringLiteral("settings")),
                          true, target, &error),
                sourcePath) << error.toStdString();
        EXPECT_FALSE(QFileInfo::exists(newFile));
        EXPECT_TRUE(QFileInfo::exists(root.filePath(QStringLiteral("Contents/Another artist/Other album/first.mp3"))));
    }
    QSqlDatabase::removeDatabase(connection);
}

TEST(RekordboxOneLibrary, EditsPreserveOtherTracksAndPlaylists) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto initial = readOneLibrary(original);
    ASSERT_TRUE(initial.valid);
    ASSERT_EQ(initial.tracks.size(), 2);
    EXPECT_EQ(initial.tracks[0].durationSeconds, 180);
    ASSERT_EQ(initial.playlists.size(), 2);
    EXPECT_TRUE(initial.playlists[0].folder);
    EXPECT_EQ(initial.playlists[1].tracks.value(1), 1u);

    struct Edit {
        QString field;
        QVariant before;
        QVariant after;
    };
    const QList<Edit> edits{
            {QStringLiteral("title"), QStringLiteral("First"), QString::fromUtf8("Título 🎵")},
            {QStringLiteral("artist"), QStringLiteral("Shared artist"), QStringLiteral("New artist")},
            {QStringLiteral("album"), QStringLiteral("Shared album"), QStringLiteral("New album")},
            {QStringLiteral("genre"), QStringLiteral("House"), QStringLiteral("New genre")},
            {QStringLiteral("comment"), QStringLiteral("Original"), QString(300, QChar('A'))},
            {QStringLiteral("rating"), 2, 5},
            {QStringLiteral("year"), 2020, 2024},
            {QStringLiteral("tracknumber"), 1, 42}};
    auto bytes = original;
    for (const auto& edit : edits) {
        EXPECT_TRUE(editOneLibrary(bytes, 1, edit.field, QStringLiteral("stale"), edit.after).isEmpty());
        bytes = editOneLibrary(bytes, 1, edit.field, edit.before, edit.after);
        ASSERT_FALSE(bytes.isEmpty()) << edit.field.toStdString();
    }
    const auto result = readOneLibrary(bytes);
    ASSERT_TRUE(result.valid);
    ASSERT_EQ(result.tracks.size(), 2);
    const auto& first = result.tracks[0];
    EXPECT_EQ(first.title, edits[0].after.toString());
    EXPECT_EQ(first.artist, edits[1].after.toString());
    EXPECT_EQ(first.album, edits[2].after.toString());
    EXPECT_EQ(first.genre, edits[3].after.toString());
    EXPECT_EQ(first.comment, edits[4].after.toString());
    EXPECT_EQ(first.rating, 5);
    EXPECT_EQ(first.year, 2024);
    EXPECT_EQ(first.trackNumber, 42);
    EXPECT_EQ(result.tracks[1].artist, initial.tracks[1].artist);
    EXPECT_EQ(result.tracks[1].album, initial.tracks[1].album);
    EXPECT_EQ(result.tracks[1].genre, initial.tracks[1].genre);
    EXPECT_EQ(result.playlists[1].tracks, initial.playlists[1].tracks);
    EXPECT_TRUE(editOneLibrary(bytes, 1, QStringLiteral("rating"), 5, 6).isEmpty());
    bytes[100] = char(bytes[100] ^ 1);
    EXPECT_TRUE(decryptOneLibrary(bytes).isEmpty());
    EXPECT_TRUE(readOneLibrary(original).valid);
}

TEST(RekordboxOneLibrary, FirstNumericEditsPreservePlaylistOrderAndRepeats) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto bytes = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(bytes.isEmpty());
    for (const auto& field : {QStringLiteral("rating"),
                 QStringLiteral("year"), QStringLiteral("tracknumber")}) {
        EXPECT_TRUE(editOneLibrary(bytes, 2, field, 1, 3).isEmpty());
        bytes = editOneLibrary(bytes, 2, field, 0, 3);
        ASSERT_FALSE(bytes.isEmpty()) << field.toStdString();
        EXPECT_TRUE(editOneLibrary(bytes, 2, field, 0, 4).isEmpty());
    }
    const auto contents = readOneLibrary(bytes);
    ASSERT_TRUE(contents.valid);
    ASSERT_EQ(contents.tracks.size(), 2);
    EXPECT_EQ(contents.tracks[1].rating, 3);
    EXPECT_EQ(contents.tracks[1].year, 3);
    EXPECT_EQ(contents.tracks[1].trackNumber, 3);
    ASSERT_EQ(contents.playlists.size(), 2);
    const QMap<int, quint32> expected{{1, 1}, {3, 2}, {7, 1}};
    EXPECT_EQ(contents.playlists[1].tracks, expected);
}

TEST(RekordboxOneLibrary, RenamePlaylistAndUndoPreserveOtherContents) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("fixture.sqlite"));
    const auto templateBytes = exampleOneLibrary(path);
    ASSERT_FALSE(templateBytes.isEmpty());
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(QFile::encodeName(path).constData(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
                      "INSERT INTO playlist VALUES(3,1,1,'Closing',0);"
                      "INSERT INTO playlist VALUES(4,0,1,'Other root',0);"
                      "INSERT INTO playlist VALUES(5,1,2,'Caf'||char(101,769),0);",
                      nullptr, nullptr, nullptr),
            SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto original = encryptOneLibrary(file.readAll(), templateBytes);
    file.close();
    ASSERT_FALSE(original.isEmpty());
    const auto initial = readOneLibrary(original);
    ASSERT_TRUE(initial.valid);
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("stale"), QStringLiteral("New")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QStringLiteral("closing")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 1, QStringLiteral("Set"), QStringLiteral("New")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QStringLiteral("  ")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QStringLiteral(" New ")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QStringLiteral("A\nB")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QString::fromUtf8("Café")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QStringLiteral("A-->B")).isEmpty());
    EXPECT_TRUE(renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QString(1, QChar::Null)).isEmpty());
    const auto renamed = renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QStringLiteral("Other root"));
    ASSERT_FALSE(renamed.isEmpty());
    const auto verify = [&](const QByteArray& bytes, const QString& expectedName) {
        const auto contents = readOneLibrary(bytes);
        ASSERT_TRUE(contents.valid);
        ASSERT_EQ(contents.playlists.size(), initial.playlists.size());
        ASSERT_EQ(contents.tracks.size(), initial.tracks.size());
        for (qsizetype i = 0; i < contents.playlists.size(); ++i) {
            const auto& actual = contents.playlists[i];
            const auto& before = initial.playlists[i];
            EXPECT_EQ(actual.id, before.id);
            EXPECT_EQ(actual.parent, before.parent);
            EXPECT_EQ(actual.sequence, before.sequence);
            EXPECT_EQ(actual.folder, before.folder);
            EXPECT_EQ(actual.tracks, before.tracks);
            EXPECT_EQ(actual.name, actual.id == 2 ? expectedName : before.name);
        }
        for (qsizetype i = 0; i < contents.tracks.size(); ++i) {
            EXPECT_EQ(contents.tracks[i].title, initial.tracks[i].title);
            EXPECT_EQ(contents.tracks[i].comment, initial.tracks[i].comment);
        }
    };
    verify(renamed, QStringLiteral("Other root"));
    EXPECT_TRUE(renameOneLibraryPlaylist(renamed, 2, QStringLiteral("Opening"), QStringLiteral("New")).isEmpty());
    const auto restored = renameOneLibraryPlaylist(renamed, 2, QStringLiteral("Other root"), QStringLiteral("Opening"));
    ASSERT_FALSE(restored.isEmpty());
    verify(restored, QStringLiteral("Opening"));
}

TEST(RekordboxOneLibrary, CreatePlaylistsAppendsAndPreservesExistingContents) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto initial = readOneLibrary(original);
    ASSERT_TRUE(initial.valid);
    ASSERT_EQ(initial.playlists.size(), 2);
    EXPECT_TRUE(createOneLibraryPlaylist(original, 99, QStringLiteral("New")).isEmpty());
    EXPECT_TRUE(createOneLibraryPlaylist(original, 2, QStringLiteral("New")).isEmpty());
    EXPECT_TRUE(createOneLibraryPlaylist(original, 0, QStringLiteral("set")).isEmpty());
    EXPECT_TRUE(createOneLibraryPlaylist(original, 1, QStringLiteral("opening")).isEmpty());
    EXPECT_TRUE(createOneLibraryPlaylist(original, 0, QStringLiteral(" ")).isEmpty());
    EXPECT_TRUE(createOneLibraryPlaylist(original, 1, QStringLiteral("A-->B")).isEmpty());
    const auto root = createOneLibraryPlaylist(original, 0, QStringLiteral("Opening"));
    ASSERT_FALSE(root.isEmpty());
    const auto folder = createOneLibraryPlaylist(root, 1, QStringLiteral("Closing"));
    ASSERT_FALSE(folder.isEmpty());
    const auto contents = readOneLibrary(folder);
    ASSERT_TRUE(contents.valid);
    ASSERT_EQ(contents.playlists.size(), 4);
    QMap<quint32, OneLibraryPlaylist> playlists;
    for (const auto& playlist : contents.playlists) {
        playlists.insert(playlist.id, playlist);
    }
    ASSERT_TRUE(playlists.contains(3));
    ASSERT_TRUE(playlists.contains(4));
    EXPECT_EQ(playlists[3].parent, 0u);
    EXPECT_EQ(playlists[3].sequence, 1);
    EXPECT_EQ(playlists[3].name, QStringLiteral("Opening"));
    EXPECT_FALSE(playlists[3].folder);
    EXPECT_TRUE(playlists[3].tracks.isEmpty());
    EXPECT_EQ(playlists[4].parent, 1u);
    EXPECT_EQ(playlists[4].sequence, 1);
    EXPECT_EQ(playlists[4].name, QStringLiteral("Closing"));
    EXPECT_FALSE(playlists[4].folder);
    EXPECT_TRUE(playlists[4].tracks.isEmpty());
    for (const auto& before : initial.playlists) {
        ASSERT_TRUE(playlists.contains(before.id));
        const auto& after = playlists[before.id];
        EXPECT_EQ(after.parent, before.parent);
        EXPECT_EQ(after.sequence, before.sequence);
        EXPECT_EQ(after.name, before.name);
        EXPECT_EQ(after.folder, before.folder);
        EXPECT_EQ(after.tracks, before.tracks);
    }
    ASSERT_EQ(contents.tracks.size(), initial.tracks.size());
    for (qsizetype i = 0; i < contents.tracks.size(); ++i) {
        EXPECT_EQ(contents.tracks[i].title, initial.tracks[i].title);
        EXPECT_EQ(contents.tracks[i].comment, initial.tracks[i].comment);
    }
}

TEST(RekordboxOneLibrary, SetPlaylistTracksHandlesGapsRepeatsAndEmptyPlaylists) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto initial = readOneLibrary(original);
    ASSERT_TRUE(initial.valid);
    ASSERT_EQ(initial.playlists.size(), 2);
    const auto previous = initial.playlists[1].tracks;
    const QMap<int, quint32> gapped{{1, 1}, {3, 2}, {7, 1}};
    ASSERT_EQ(previous, gapped);
    EXPECT_TRUE(setOneLibraryPlaylistTracks(original, 2, previous, {1, 2, 1}).isEmpty());
    EXPECT_TRUE(setOneLibraryPlaylistTracks(original, 1, {}, {1}).isEmpty());
    EXPECT_TRUE(setOneLibraryPlaylistTracks(original, 99, {}, {1}).isEmpty());
    EXPECT_TRUE(setOneLibraryPlaylistTracks(original, 2, {}, {1}).isEmpty());
    EXPECT_TRUE(setOneLibraryPlaylistTracks(original, 2, previous, {1, 99}).isEmpty());
    EXPECT_TRUE(setOneLibraryPlaylistTracks(original, 2, previous, {0}).isEmpty());
    const auto reordered = setOneLibraryPlaylistTracks(original, 2, previous, {2, 1, 2, 1});
    ASSERT_FALSE(reordered.isEmpty());
    const auto changed = readOneLibrary(reordered);
    ASSERT_TRUE(changed.valid);
    ASSERT_EQ(changed.playlists.size(), 2);
    const QMap<int, quint32> expected{{1, 2}, {2, 1}, {3, 2}, {4, 1}};
    EXPECT_EQ(changed.playlists[1].tracks, expected);
    EXPECT_EQ(changed.playlists[0].tracks, initial.playlists[0].tracks);
    EXPECT_EQ(changed.playlists[1].name, initial.playlists[1].name);
    ASSERT_EQ(changed.tracks.size(), initial.tracks.size());
    for (qsizetype i = 0; i < changed.tracks.size(); ++i) {
        EXPECT_EQ(changed.tracks[i].title, initial.tracks[i].title);
        EXPECT_EQ(changed.tracks[i].comment, initial.tracks[i].comment);
    }
    EXPECT_TRUE(setOneLibraryPlaylistTracks(reordered, 2, previous, {}).isEmpty());
    const auto removed = setOneLibraryPlaylistTracks(reordered, 2, expected, {2});
    ASSERT_FALSE(removed.isEmpty());
    const QMap<int, quint32> one{{1, 2}};
    const auto empty = setOneLibraryPlaylistTracks(removed, 2, one, {});
    ASSERT_FALSE(empty.isEmpty());
    const auto emptyContents = readOneLibrary(empty);
    ASSERT_TRUE(emptyContents.valid);
    EXPECT_TRUE(emptyContents.playlists[1].tracks.isEmpty());
    const auto added = setOneLibraryPlaylistTracks(empty, 2, {}, {1, 1});
    ASSERT_FALSE(added.isEmpty());
    const auto addedContents = readOneLibrary(added);
    ASSERT_TRUE(addedContents.valid);
    const QMap<int, quint32> repeats{{1, 1}, {2, 1}};
    EXPECT_EQ(addedContents.playlists[1].tracks, repeats);
}

TEST(RekordboxOneLibrary, SetPlaylistTracksRejectsAmbiguousRowsAndExtraColumns) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("fixture.sqlite"));
    const auto original = exampleOneLibrary(path);
    ASSERT_FALSE(original.isEmpty());
    const auto modify = [&](const char* sql) -> QByteArray {
        sqlite3* db = nullptr;
        if (sqlite3_open(QFile::encodeName(path).constData(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return {};
        }
        const bool ok = sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
        sqlite3_close(db);
        QFile file(path);
        return ok && file.open(QIODevice::ReadOnly)
                ? encryptOneLibrary(file.readAll(), original)
                : QByteArray{};
    };
    const auto ambiguous = modify("INSERT INTO playlist_content VALUES(2,2,1)");
    ASSERT_FALSE(ambiguous.isEmpty());
    const QMap<int, quint32> previous{{1, 1}, {3, 2}, {7, 1}};
    EXPECT_TRUE(setOneLibraryPlaylistTracks(ambiguous, 2, previous, {2}).isEmpty());
    const auto extra = modify("DELETE FROM playlist_content WHERE playlist_id=2 AND content_id=2 AND sequenceNo=1;"
                              "ALTER TABLE playlist_content ADD COLUMN unknown TEXT DEFAULT 'preserve'");
    ASSERT_FALSE(extra.isEmpty());
    EXPECT_TRUE(setOneLibraryPlaylistTracks(extra, 2, previous, {2}).isEmpty());
}

TEST(RekordboxOneLibrary, MovePlaylistReordersAndPreservesContents) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto added = createOneLibraryPlaylist(original, 1, QStringLiteral("Second"));
    ASSERT_FALSE(added.isEmpty());
    const auto library = createOneLibraryPlaylist(added, 0, QStringLiteral("Root"));
    ASSERT_FALSE(library.isEmpty());
    const auto index = [](const QByteArray& bytes) {
        QMap<quint32, OneLibraryPlaylist> result;
        for (const auto& playlist : readOneLibrary(bytes).playlists) {
            result.insert(playlist.id, playlist);
        }
        return result;
    };
    const auto before = index(library);
    ASSERT_EQ(before.size(), 4);
    const auto opening = before.value(2);
    EXPECT_TRUE(moveOneLibraryPlaylist(library, opening, 1, 0).isEmpty());
    EXPECT_TRUE(moveOneLibraryPlaylist(library, opening, 1, 1).isEmpty());
    EXPECT_TRUE(moveOneLibraryPlaylist(library, opening, 1, 3).isEmpty());
    EXPECT_TRUE(moveOneLibraryPlaylist(library, opening, 2, 0).isEmpty());
    EXPECT_TRUE(moveOneLibraryPlaylist(library, before.value(1), 0, 0).isEmpty());
    auto stale = opening;
    ++stale.sequence;
    EXPECT_TRUE(moveOneLibraryPlaylist(library, stale, 0, 0).isEmpty());
    stale = opening;
    stale.tracks.clear();
    EXPECT_TRUE(moveOneLibraryPlaylist(library, stale, 0, 0).isEmpty());
    const auto reordered = moveOneLibraryPlaylist(library, opening, 1, -1);
    ASSERT_FALSE(reordered.isEmpty());
    const auto after = index(reordered);
    ASSERT_EQ(after.size(), 4);
    EXPECT_EQ(after.value(2).sequence, 1);
    EXPECT_EQ(after.value(3).sequence, 0);
    EXPECT_EQ(after.value(2).tracks, opening.tracks);
    const auto moved = moveOneLibraryPlaylist(reordered, after.value(2), 0, 1);
    ASSERT_FALSE(moved.isEmpty());
    const auto root = index(moved);
    EXPECT_EQ(root.value(2).parent, 0u);
    EXPECT_EQ(root.value(2).sequence, 1);
    EXPECT_EQ(root.value(4).sequence, 2);
    EXPECT_EQ(root.value(3).sequence, 0);
    EXPECT_EQ(root.value(2).tracks, opening.tracks);
    const auto back = moveOneLibraryPlaylist(moved, root.value(2), 1, 0);
    ASSERT_FALSE(back.isEmpty());
    const auto final = index(back);
    EXPECT_EQ(final.value(2).parent, 1u);
    EXPECT_EQ(final.value(2).sequence, 0);
    EXPECT_EQ(final.value(3).sequence, 1);
    EXPECT_EQ(final.value(2).tracks, opening.tracks);
    EXPECT_EQ(readOneLibrary(back).tracks.size(), readOneLibrary(library).tracks.size());
}

TEST(RekordboxOneLibrary, MovePlaylistPreservesSequenceSlotsAndNullParents) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("fixture.sqlite"));
    const auto original = exampleOneLibrary(path);
    ASSERT_FALSE(original.isEmpty());
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(QFile::encodeName(path).constData(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "UPDATE playlist SET playlist_id_parent=NULL,sequenceNo=2 WHERE playlist_id=1;"
                              "INSERT INTO playlist VALUES(3,NULL,5,'Root',0);"
                              "INSERT INTO playlist VALUES(4,0,9,'Last',0);",
                      nullptr, nullptr, nullptr),
            SQLITE_OK);
    sqlite3_close(db);
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto library = encryptOneLibrary(file.readAll(), original);
    file.close();
    ASSERT_FALSE(library.isEmpty());
    OneLibraryPlaylist target{};
    for (const auto& playlist : readOneLibrary(library).playlists) {
        if (playlist.id == 3) {
            target = playlist;
        }
    }
    ASSERT_EQ(target.id, 3u);
    const auto moved = moveOneLibraryPlaylist(library, target, 0, 0);
    ASSERT_FALSE(moved.isEmpty());
    QMap<quint32, int> sequences;
    for (const auto& playlist : readOneLibrary(moved).playlists) {
        sequences.insert(playlist.id, playlist.sequence);
    }
    EXPECT_EQ(sequences.value(3), 2);
    EXPECT_EQ(sequences.value(1), 5);
    EXPECT_EQ(sequences.value(4), 9);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const auto plain = decryptOneLibrary(moved);
    ASSERT_EQ(file.write(plain), plain.size());
    file.close();
    ASSERT_EQ(sqlite3_open(QFile::encodeName(path).constData(), &db), SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT playlist_id_parent IS NULL FROM playlist WHERE playlist_id=1",
                      -1, &statement, nullptr),
            SQLITE_OK);
    ASSERT_EQ(sqlite3_step(statement), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(statement, 0), 1);
    sqlite3_finalize(statement);
    sqlite3_close(db);
}

TEST(RekordboxOneLibrary, MovePlaylistRejectsDuplicateNames) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto duplicate = createOneLibraryPlaylist(original, 0, QStringLiteral("Opening"));
    ASSERT_FALSE(duplicate.isEmpty());
    for (const auto& playlist : readOneLibrary(duplicate).playlists) {
        if (playlist.id == 2) {
            EXPECT_TRUE(moveOneLibraryPlaylist(duplicate, playlist, 0, -1).isEmpty());
            return;
        }
    }
    FAIL();
}

TEST(RekordboxOneLibrary, RemovePlaylistPreservesTracksAndClosesSiblingGap) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto root = createOneLibraryPlaylist(original, 0, QStringLiteral("Root"));
    ASSERT_FALSE(root.isEmpty());
    const auto child = createOneLibraryPlaylist(root, 1, QStringLiteral("Child"));
    ASSERT_FALSE(child.isEmpty());
    const auto last = createOneLibraryPlaylist(child, 1, QStringLiteral("Last"));
    ASSERT_FALSE(last.isEmpty());
    const auto initial = readOneLibrary(last);
    ASSERT_TRUE(initial.valid);
    QMap<quint32, OneLibraryPlaylist> before;
    for (const auto& playlist : initial.playlists) {
        before.insert(playlist.id, playlist);
    }
    ASSERT_EQ(before.size(), 5);
    const auto target = before.value(2);
    auto stale = target;
    stale.name = QStringLiteral("stale");
    EXPECT_TRUE(removeOneLibraryPlaylist(last, stale).isEmpty());
    stale = target;
    ++stale.parent;
    EXPECT_TRUE(removeOneLibraryPlaylist(last, stale).isEmpty());
    stale = target;
    ++stale.sequence;
    EXPECT_TRUE(removeOneLibraryPlaylist(last, stale).isEmpty());
    stale = target;
    stale.tracks.remove(1);
    EXPECT_TRUE(removeOneLibraryPlaylist(last, stale).isEmpty());
    EXPECT_TRUE(removeOneLibraryPlaylist(last, before.value(1)).isEmpty());
    const auto removed = removeOneLibraryPlaylist(last, target);
    ASSERT_FALSE(removed.isEmpty());
    const auto contents = readOneLibrary(removed);
    ASSERT_TRUE(contents.valid);
    ASSERT_EQ(contents.tracks.size(), initial.tracks.size());
    ASSERT_EQ(contents.playlists.size(), 4);
    QMap<quint32, OneLibraryPlaylist> after;
    for (const auto& playlist : contents.playlists) {
        after.insert(playlist.id, playlist);
    }
    EXPECT_FALSE(after.contains(2));
    for (const auto id : {1u, 3u, 4u, 5u}) {
        ASSERT_TRUE(after.contains(id));
        EXPECT_EQ(after[id].sequence, before[id].sequence - (id >= 4 ? 1 : 0));
        EXPECT_EQ(after[id].parent, before[id].parent);
        EXPECT_EQ(after[id].name, before[id].name);
        EXPECT_EQ(after[id].tracks, before[id].tracks);
    }
    for (qsizetype i = 0; i < contents.tracks.size(); ++i) {
        EXPECT_EQ(contents.tracks[i].title, initial.tracks[i].title);
        EXPECT_EQ(contents.tracks[i].comment, initial.tracks[i].comment);
    }
    const auto removedEmpty = removeOneLibraryPlaylist(removed, after[4]);
    ASSERT_FALSE(removedEmpty.isEmpty());
    const auto finalContents = readOneLibrary(removedEmpty);
    ASSERT_TRUE(finalContents.valid);
    ASSERT_EQ(finalContents.playlists.size(), 3);
    for (const auto& playlist : finalContents.playlists) {
        EXPECT_NE(playlist.id, 4u);
        if (playlist.id == 5) {
            EXPECT_EQ(playlist.sequence, 0);
        }
    }
}

TEST(RekordboxOneLibrary, RemovePlaylistRejectsChildrenAndAmbiguousSiblingOrder) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("fixture.sqlite"));
    const auto original = exampleOneLibrary(path);
    ASSERT_FALSE(original.isEmpty());
    const auto modify = [&](const char* sql) -> QByteArray {
        sqlite3* db = nullptr;
        if (sqlite3_open(QFile::encodeName(path).constData(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return {};
        }
        const bool ok = sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
        sqlite3_close(db);
        QFile file(path);
        return ok && file.open(QIODevice::ReadOnly)
                ? encryptOneLibrary(file.readAll(), original)
                : QByteArray{};
    };
    const auto withChild = modify("INSERT INTO playlist VALUES(3,2,0,'Child',0)");
    ASSERT_FALSE(withChild.isEmpty());
    const auto initial = readOneLibrary(withChild);
    ASSERT_TRUE(initial.valid);
    OneLibraryPlaylist target{};
    for (const auto& playlist : initial.playlists) {
        if (playlist.id == 2) {
            target = playlist;
        }
    }
    ASSERT_EQ(target.id, 2u);
    EXPECT_TRUE(removeOneLibraryPlaylist(withChild, target).isEmpty());
    const auto ambiguous = modify("DELETE FROM playlist WHERE playlist_id=3;"
                                  "INSERT INTO playlist VALUES(3,1,0,'Sibling',0)");
    ASSERT_FALSE(ambiguous.isEmpty());
    EXPECT_TRUE(removeOneLibraryPlaylist(ambiguous, target).isEmpty());
}

TEST(RekordboxOneLibrary, SavePlaylistChangesRequiresStableReadyDevice) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto edited = renameOneLibraryPlaylist(original, 2, QStringLiteral("Opening"), QStringLiteral("New"));
    ASSERT_FALSE(edited.isEmpty());
    const auto path = dir.filePath(QStringLiteral("exportLibrary.db"));
    QFile source(path);
    ASSERT_TRUE(source.open(QIODevice::WriteOnly));
    ASSERT_EQ(source.write(original), original.size());
    source.close();
    const auto settings = dir.filePath(QStringLiteral("settings"));
    bool present = true;
    bool ready = true;
    WriteTarget target{path, [&] { return present; }, [&] { return ready; }};
    QString error;
    const auto unchanged = [&] {
        if (!source.open(QIODevice::ReadOnly)) {
            return false;
        }
        const bool same = source.readAll() == original;
        source.close();
        return same;
    };
    present = false;
    EXPECT_FALSE(savePlaylistChanges(target, original, edited, settings, &error));
    EXPECT_FALSE(error.isEmpty());
    EXPECT_TRUE(unchanged());
    present = true;
    ready = false;
    EXPECT_FALSE(savePlaylistChanges(target, original, edited, settings, &error));
    EXPECT_TRUE(unchanged());
    ready = true;
    EXPECT_FALSE(savePlaylistChanges(target, edited, original, settings, &error));
    EXPECT_TRUE(unchanged());
    EXPECT_FALSE(savePlaylistChanges(target, original, QByteArray("invalid"), settings, &error));
    EXPECT_TRUE(unchanged());
    {
        ASSERT_TRUE(QDir().mkpath(settings));
        QLockFile lock(QDir(settings).filePath(QStringLiteral("write.lock")));
        ASSERT_TRUE(lock.tryLock(0));
        EXPECT_FALSE(savePlaylistChanges(target, original, edited, settings, &error));
        EXPECT_TRUE(unchanged());
    }
    QFile pending(path + QStringLiteral("-wal"));
    ASSERT_TRUE(pending.open(QIODevice::WriteOnly));
    pending.close();
    EXPECT_FALSE(savePlaylistChanges(target, original, edited, settings, &error));
    EXPECT_TRUE(unchanged());
    ASSERT_TRUE(pending.remove());
    EXPECT_TRUE(savePlaylistChanges(target, original, edited, settings, &error)) << error.toStdString();
    ASSERT_TRUE(source.open(QIODevice::ReadOnly));
    EXPECT_EQ(source.readAll(), edited);
    source.close();
    EXPECT_TRUE(QDir(settings).entryList(QDir::Files).isEmpty());
    EXPECT_FALSE(savePlaylistChanges(target, original, edited, settings, &error));
}

TEST(RekordboxOneLibrary, PendingSqliteFilesBlockSavesUntilRecovery) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto path = dir.filePath(QStringLiteral("exportLibrary.db"));
    QFile source(path);
    ASSERT_TRUE(source.open(QIODevice::WriteOnly));
    ASSERT_EQ(source.write(original), original.size());
    source.close();
    const auto connection = QUuid::createUuid().toString();
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral(
                "CREATE TABLE rekordbox_library(id INTEGER PRIMARY KEY,rb_id INTEGER,"
                "title TEXT,comment TEXT,pdb_path TEXT)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library VALUES(1,1,'First','Original',?)"));
        query.addBindValue(path);
        ASSERT_TRUE(query.exec());
        query.finish();
        QString error;
        const auto save = [&](const WriteTarget& target) {
            return saveInlineComment(db, 1, QStringLiteral("Original"),
                    QStringLiteral("Updated"), dir.path(), true, target, &error);
        };
        WriteTarget target{path, [] { return true; }};
        for (const auto& suffix : {QStringLiteral("-wal"), QStringLiteral("-shm"),
                     QStringLiteral("-journal")}) {
            QFile pending(path + suffix);
            ASSERT_TRUE(pending.open(QIODevice::WriteOnly));
            ASSERT_EQ(pending.write("pending"), 7);
            pending.close();
            EXPECT_TRUE(save({}).isEmpty());
            EXPECT_FALSE(error.isEmpty());
            EXPECT_TRUE(save(target).isEmpty());
            EXPECT_FALSE(error.isEmpty());
            ASSERT_TRUE(pending.open(QIODevice::ReadOnly));
            EXPECT_EQ(pending.readAll(), QByteArray("pending"));
            ASSERT_TRUE(pending.remove());
        }
        QFile lateJournal(path + QStringLiteral("-journal"));
        int checks = 0;
        target.readyToWrite = [&] {
            if (++checks == 2) {
                const bool opened = lateJournal.open(QIODevice::WriteOnly);
                lateJournal.close();
                return opened;
            }
            return true;
        };
        EXPECT_TRUE(save(target).isEmpty());
        EXPECT_FALSE(error.isEmpty());
        ASSERT_TRUE(source.open(QIODevice::ReadOnly));
        EXPECT_EQ(source.readAll(), original);
        source.close();
        ASSERT_TRUE(lateJournal.remove());
        ASSERT_TRUE(query.exec(QStringLiteral(
                "CREATE TEMP TRIGGER reject_edit BEFORE UPDATE ON rekordbox_library "
                "BEGIN SELECT RAISE(FAIL, 'simulated local update failure'); END")));
        EXPECT_TRUE(save(target).isEmpty());
        ASSERT_TRUE(source.open(QIODevice::ReadOnly));
        EXPECT_EQ(source.readAll(), original);
        source.close();
        ASSERT_TRUE(query.exec(QStringLiteral("DROP TRIGGER reject_edit")));
        EXPECT_EQ(save(target), path);
        EXPECT_TRUE(error.isEmpty());
        ASSERT_TRUE(source.open(QIODevice::ReadOnly));
        const auto result = readOneLibrary(source.readAll());
        ASSERT_TRUE(result.valid);
        ASSERT_EQ(result.tracks.size(), 2);
        EXPECT_EQ(result.tracks[0].comment, QStringLiteral("Updated"));
    }
    QSqlDatabase::removeDatabase(connection);
}

TEST(RekordboxOneLibrary, SequentialEditsUseTheLocalCopy) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto original = exampleOneLibrary(dir.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    const auto path = dir.filePath(QStringLiteral("exportLibrary.db"));
    QFile source(path);
    ASSERT_TRUE(source.open(QIODevice::WriteOnly));
    ASSERT_EQ(source.write(original), original.size());
    source.close();
    const auto connection = QUuid::createUuid().toString();
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral(
                "CREATE TABLE rekordbox_library(id INTEGER PRIMARY KEY,rb_id INTEGER,"
                "title TEXT,comment TEXT,pdb_path TEXT)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library VALUES(1,1,'First','Original',?)"));
        query.addBindValue(path);
        ASSERT_TRUE(query.exec());
        query.finish();
        const auto first = saveInlineTitle(db, 1, QStringLiteral("First"),
                QStringLiteral("Edited"), dir.path(), true);
        ASSERT_FALSE(first.isEmpty());
        const auto second = saveInlineComment(db, 1, QStringLiteral("Original"),
                QStringLiteral("Updated"), dir.path(), true);
        ASSERT_FALSE(second.isEmpty());
        QFile copy(second);
        ASSERT_TRUE(copy.open(QIODevice::ReadOnly));
        const auto contents = readOneLibrary(copy.readAll());
        ASSERT_TRUE(contents.valid);
        ASSERT_EQ(contents.tracks.size(), 2);
        EXPECT_EQ(contents.tracks[0].title, QStringLiteral("Edited"));
        EXPECT_EQ(contents.tracks[0].comment, QStringLiteral("Updated"));
        ASSERT_TRUE(source.open(QIODevice::ReadOnly));
        EXPECT_EQ(source.readAll(), original);
        source.close();
    }
    QSqlDatabase::removeDatabase(connection);
}

TEST(RekordboxOneLibrary, RepairLegacyReferencesFromSnapshots) {
    const auto legacyPath = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_PAIRED_PDB");
    const auto libraryPath = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_ONELIBRARY_SNAPSHOT");
    if (legacyPath.isEmpty() || libraryPath.isEmpty()) {
        GTEST_SKIP() << "Paired local export snapshots not supplied";
    }
    QFile legacyFile(legacyPath), libraryFile(libraryPath);
    ASSERT_TRUE(legacyFile.open(QIODevice::ReadOnly));
    ASSERT_TRUE(libraryFile.open(QIODevice::ReadOnly));
    const auto legacy = legacyFile.readAll();
    auto contents = readOneLibrary(libraryFile.readAll());
    ASSERT_TRUE(contents.valid);
    const auto unchanged = repairLegacyReferences(legacy, contents);
    ASSERT_TRUE(unchanged.valid);
    EXPECT_EQ(unchanged.repaired, legacy);
    EXPECT_TRUE(unchanged.changes.isEmpty());
    auto expected = legacy;
    int edits = 0;
    for (auto& track : contents.tracks) {
        if (track.id == 3) {
            expected = editReference(expected, track.id, ReferenceField::Artist,
                    track.artist, QStringLiteral("Test Artist"), true);
            track.artist = QStringLiteral("Test Artist");
        } else if (track.id == 5) {
            expected = editReference(expected, track.id, ReferenceField::Album,
                    track.album, QStringLiteral("Test Album"), true);
            track.album = QStringLiteral("Test Album");
        } else if (track.id == 27) {
            expected = editReference(expected, track.id, ReferenceField::Genre,
                    track.genre, QStringLiteral("Test Genre"), true);
            track.genre = QStringLiteral("Test Genre");
        } else {
            continue;
        }
        ASSERT_FALSE(expected.isEmpty());
        ++edits;
    }
    ASSERT_EQ(edits, 3);
    const auto repaired = repairLegacyReferences(legacy, contents);
    ASSERT_TRUE(repaired.valid);
    EXPECT_EQ(repaired.changes.size(), 3);
    EXPECT_EQ(repaired.repaired, expected);
    const auto again = repairLegacyReferences(repaired.repaired, contents);
    EXPECT_TRUE(again.valid);
    EXPECT_TRUE(again.changes.isEmpty());
    EXPECT_EQ(again.repaired, repaired.repaired);
    ASSERT_FALSE(contents.tracks.isEmpty());
    EXPECT_FALSE(repairLegacyReferences(QByteArray("invalid"), contents).valid);
    contents.valid = false;
    EXPECT_FALSE(repairLegacyReferences(legacy, contents).valid);
    contents.valid = true;
    contents.tracks[0].path = QStringLiteral("../unsafe");
    EXPECT_FALSE(repairLegacyReferences(legacy, contents).valid);
}

}
