#include "library/rekordbox/onelibrary.h"
#include "library/rekordbox/onelibrarycodec.h"
#include "library/rekordbox/commentlab.h"

#include <gtest/gtest.h>
#include <QFile>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include "test/rekordboxonelibrary_fixture.h"

namespace {
using namespace mixxx::rekordbox;
using mixxx::rekordbox::test::exampleOneLibrary;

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

}
