#include "library/rekordbox/rekordboxfeature.h"
#include "library/rekordbox/commentlab.h"
#include "library/rekordbox/onelibrary.h"
#include "library/dao/trackschema.h"
#include "library/basetrackcache.h"
#include "library/starrating.h"
#include "library/treeitem.h"
#include "library/tabledelegates/stareditor.h"
#include "widget/wtracktableview.h"
#include "test/librarytest.h"
#include "test/rekordboxonelibrary_fixture.h"

#include <QCoreApplication>
#include <QAbstractItemDelegate>
#include <QCryptographicHash>
#include <QEvent>
#include <QFile>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QStyleOptionViewItem>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSqlQuery>
#include <QTemporaryDir>

namespace {

class RekordboxModelTest : public LibraryTest {
};

TEST_F(RekordboxModelTest, ImportsOneLibraryAfterPendingJournalClears) {
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    ASSERT_TRUE(QDir(folder.path()).mkpath(QStringLiteral("PIONEER/rekordbox")));
    const auto path = folder.filePath(QStringLiteral("PIONEER/rekordbox/exportLibrary.db"));
    const auto original = mixxx::rekordbox::test::exampleOneLibrary(
            folder.filePath(QStringLiteral("fixture.sqlite")));
    ASSERT_FALSE(original.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(original), original.size());
    file.close();

    auto db = dbConnection();
    ASSERT_TRUE(mixxx::rekordbox::createDeviceTables(db));
    TreeItem device(QStringLiteral("Test"), QVariantList{folder.path()});
    QFile journal(path + QStringLiteral("-journal"));
    ASSERT_TRUE(journal.open(QIODevice::WriteOnly));
    journal.close();
    EXPECT_TRUE(mixxx::rekordbox::importDevice(db, &device).isEmpty());
    EXPECT_FALSE(device.hasChildren());
    QSqlQuery query(db);
    ASSERT_TRUE(query.exec(QStringLiteral("SELECT count(*) FROM rekordbox_playlists")));
    ASSERT_TRUE(query.next());
    EXPECT_EQ(query.value(0).toInt(), 0);
    query.finish();
    ASSERT_TRUE(journal.remove());
    ASSERT_EQ(mixxx::rekordbox::importDevice(db, &device), folder.path());
    ASSERT_EQ(device.childRows(), 1);
    EXPECT_EQ(device.child(0)->getLabel(), QStringLiteral("Set"));
    ASSERT_EQ(device.child(0)->childRows(), 1);
    EXPECT_EQ(device.child(0)->child(0)->getLabel(), QStringLiteral("Opening"));
    const auto folderData = device.child(0)->getData().toList();
    const auto playlistData = device.child(0)->child(0)->getData().toList();
    EXPECT_EQ(folderData.value(2).toUInt(), 1u);
    EXPECT_TRUE(folderData.value(3).toBool());
    EXPECT_EQ(playlistData.value(2).toUInt(), 2u);
    EXPECT_FALSE(playlistData.value(3).toBool());
    ASSERT_TRUE(query.exec(QStringLiteral(
            "SELECT l.rb_id,l.location,l.analyze_path FROM rekordbox_playlist_tracks t "
            "JOIN rekordbox_playlists p ON p.id=t.playlist_id "
            "LEFT JOIN rekordbox_library l ON l.id=t.track_id "
            "WHERE p.name LIKE '%-->Set-->Opening' ORDER BY t.position")));
    ASSERT_TRUE(query.next());
    EXPECT_EQ(query.value(0).toInt(), 1);
    EXPECT_EQ(query.value(1).toString(), folder.filePath(QStringLiteral("Contents/first.mp3")));
    EXPECT_EQ(query.value(2).toString(), folder.filePath(QStringLiteral("PIONEER/first.dat")));
    ASSERT_TRUE(query.next());
    EXPECT_EQ(query.value(0).toInt(), 2);
    EXPECT_TRUE(query.value(2).isNull());
    ASSERT_TRUE(query.next());
    EXPECT_EQ(query.value(0).toInt(), 1);
    EXPECT_FALSE(query.next());
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(file.readAll(), original);
}

TEST_F(RekordboxModelTest, EditsThroughThePlaylistModel) {
    const auto usbPath = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_WRITABLE_EXPORT");
    const bool direct = !usbPath.isEmpty();
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const auto path = direct ? usbPath : folder.filePath(QStringLiteral("exportLibrary.db"));
    QByteArray original;
    QFile file(path);
    if (direct) {
        const auto target = mixxx::rekordbox::configuredWriteTarget(true);
        ASSERT_EQ(target.path, path);
        ASSERT_TRUE(target.matchesDevice && target.matchesDevice());
        ASSERT_TRUE(target.readyToWrite && target.readyToWrite());
        const auto expected = qgetenv("MIXXX_TEST_REKORDBOX_EXPECTED_SHA256");
        ASSERT_EQ(expected.size(), 64);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        original = file.readAll();
        file.close();
        ASSERT_EQ(QCryptographicHash::hash(original, QCryptographicHash::Sha256).toHex().toUpper(), expected);
    } else {
        original = mixxx::rekordbox::test::exampleOneLibrary(
                folder.filePath(QStringLiteral("fixture.sqlite")));
        ASSERT_FALSE(original.isEmpty());
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(original), original.size());
        file.close();
    }
    const auto initial = mixxx::rekordbox::readOneLibrary(original);
    ASSERT_TRUE(initial.valid);
    ASSERT_GE(initial.tracks.size(), 2);
    const auto& first = initial.tracks[0];
    QByteArray lastWritten = original;
    const auto restore = qScopeGuard([&] {
        if (!direct) {
            return;
        }
        const auto target = mixxx::rekordbox::configuredWriteTarget(true);
        if (target.path != path || !target.matchesDevice || !target.matchesDevice() ||
                !target.readyToWrite || !target.readyToWrite()) {
            ADD_FAILURE() << "USB identity or rekordbox state changed. Restore from the external backup.";
            return;
        }
        QFile current(path);
        if (!current.open(QIODevice::ReadOnly)) {
            ADD_FAILURE() << "Cannot inspect USB for restoration";
            return;
        }
        const auto bytes = current.readAll();
        current.close();
        if (bytes == original) {
            return;
        }
        if (bytes != lastWritten) {
            ADD_FAILURE() << "USB changed unexpectedly. Restore from the verified external backup.";
            return;
        }
        QSaveFile output(path);
        output.setDirectWriteFallback(false);
        if (!output.open(QIODevice::WriteOnly) || output.write(original) != original.size() ||
                !output.commit()) {
            ADD_FAILURE() << "Could not restore the USB. Use the verified external backup.";
        }
    });

    auto db = dbConnection();
    QSqlQuery query(db);
    ASSERT_TRUE(query.exec(QStringLiteral(
            "CREATE TEMP TABLE rekordbox_library(id INTEGER PRIMARY KEY,rb_id INTEGER,"
            "pdb_path TEXT,artist TEXT,title TEXT,album TEXT,year INTEGER,genre TEXT,"
            "tracknumber TEXT,location TEXT,comment TEXT,rating INTEGER,duration INTEGER,"
            "bitrate TEXT,bpm FLOAT,key TEXT,key_id INTEGER,analyze_path TEXT,device TEXT,color INTEGER)")));
    ASSERT_TRUE(query.exec(QStringLiteral(
            "CREATE TEMP TABLE rekordbox_playlists(id INTEGER PRIMARY KEY,name TEXT)")));
    ASSERT_TRUE(query.exec(QStringLiteral(
            "CREATE TEMP TABLE rekordbox_playlist_tracks(playlist_id INTEGER,track_id INTEGER,position INTEGER)")));
    ASSERT_TRUE(query.exec(QStringLiteral("INSERT INTO rekordbox_playlists VALUES(1,'Test')")));
    ASSERT_TRUE(query.exec(QStringLiteral("INSERT INTO rekordbox_playlist_tracks VALUES(1,1,1)")));
    query.prepare(QStringLiteral(
            "INSERT INTO rekordbox_library(id,rb_id,pdb_path,artist,title,album,year,genre,"
            "tracknumber,location,comment,rating,duration,bitrate,bpm,key,key_id,device) "
            "VALUES(1,?,?, ?,?,?,?, ?,?,?, ?,?,180,'320',120,'Am',1,'Test')"));
    query.addBindValue(first.id);
    query.addBindValue(path);
    query.addBindValue(first.artist);
    query.addBindValue(first.title);
    query.addBindValue(first.album);
    query.addBindValue(first.year);
    query.addBindValue(first.genre);
    query.addBindValue(QString::number(first.trackNumber));
    query.addBindValue(folder.filePath(QStringLiteral("first.mp3")));
    query.addBindValue(first.comment);
    query.addBindValue(first.rating);
    ASSERT_TRUE(query.exec());
    query.finish();

    const QStringList columns{
            LIBRARYTABLE_ID, LIBRARYTABLE_ARTIST, LIBRARYTABLE_TITLE,
            LIBRARYTABLE_ALBUM, LIBRARYTABLE_YEAR, LIBRARYTABLE_GENRE,
            LIBRARYTABLE_TRACKNUMBER, TRACKLOCATIONSTABLE_LOCATION,
            LIBRARYTABLE_COMMENT, LIBRARYTABLE_RATING, LIBRARYTABLE_DURATION,
            LIBRARYTABLE_BITRATE, LIBRARYTABLE_BPM, LIBRARYTABLE_KEY,
            LIBRARYTABLE_KEY_ID, LIBRARYTABLE_COLOR};
    auto cache = QSharedPointer<BaseTrackCache>::create(internalCollection(),
            QStringLiteral("rekordbox_library"), LIBRARYTABLE_ID, columns,
            QStringList{LIBRARYTABLE_TITLE, LIBRARYTABLE_ARTIST}, false);
    cache->buildIndex();
    config()->setValue(ConfigKey("[Library]", "EnableRekordboxCommentLab"), false);
    config()->setValue(ConfigKey("[Library]", "EnableRekordboxUsbWrites"), direct);
    RekordboxPlaylistModel model(nullptr, trackCollectionManager(), cache, config());
    model.setPlaylistById(1);
    model.select();
    ASSERT_EQ(model.rowCount(), 1);
    const int titleColumn = model.fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_TITLE);
    ASSERT_GE(titleColumn, 0);
    EXPECT_FALSE(model.flags(model.index(0, titleColumn)).testFlag(Qt::ItemIsEditable));
    EXPECT_FALSE(model.setData(model.index(0, titleColumn), QStringLiteral("Edited")));
    config()->setValue(ConfigKey("[Library]", "EnableRekordboxCommentLab"), true);

    struct Edit {
        ColumnCache::Column column;
        QVariant value;
    };
    const QList<Edit> edits{
            {ColumnCache::COLUMN_LIBRARYTABLE_TITLE, QStringLiteral("Edited title")},
            {ColumnCache::COLUMN_LIBRARYTABLE_ARTIST, QStringLiteral("Edited artist")},
            {ColumnCache::COLUMN_LIBRARYTABLE_GENRE, QStringLiteral("Edited genre")},
            {ColumnCache::COLUMN_LIBRARYTABLE_ALBUM, QStringLiteral("Edited album")},
            {ColumnCache::COLUMN_LIBRARYTABLE_COMMENT, QStringLiteral("Edited comment")},
            {ColumnCache::COLUMN_LIBRARYTABLE_RATING, QVariant::fromValue(StarRating(5))},
            {ColumnCache::COLUMN_LIBRARYTABLE_YEAR, QStringLiteral("2024")},
            {ColumnCache::COLUMN_LIBRARYTABLE_TRACKNUMBER, QStringLiteral("42")}};
    int notifications = 0;
    QObject::connect(&model, &QAbstractItemModel::dataChanged,
            &model, [&notifications] { ++notifications; });
    std::unique_ptr<WTrackTableView> view;
    if (!direct) {
        view = std::make_unique<WTrackTableView>(nullptr, config(), nullptr, 1.0);
    }
    for (const auto& edit : edits) {
        const int column = model.fieldIndex(edit.column);
        ASSERT_GE(column, 0);
        const auto index = model.index(0, column);
        ASSERT_TRUE(model.flags(index).testFlag(Qt::ItemIsEditable));
        bool saved = false;
        if (view) {
            std::unique_ptr<QAbstractItemDelegate> delegate(
                    model.delegateForColumn(column, view.get()));
            ASSERT_TRUE(delegate);
            QStyleOptionViewItem option;
            option.initFrom(view.get());
            option.widget = view.get();
            option.rect = QRect(0, 0, 120, 24);
            std::unique_ptr<QWidget> editor(
                    delegate->createEditor(view->viewport(), option, index));
            ASSERT_TRUE(editor);
            delegate->setEditorData(editor.get(), index);
            if (auto* stars = qobject_cast<StarEditor*>(editor.get())) {
                stars->setStarRating(edit.value.value<StarRating>());
            } else if (auto* text = qobject_cast<QPlainTextEdit*>(editor.get())) {
                text->setPlainText(edit.value.toString());
            } else if (auto* line = qobject_cast<QLineEdit*>(editor.get())) {
                line->setText(edit.value.toString());
            } else if (auto* spin = qobject_cast<QSpinBox*>(editor.get())) {
                spin->setValue(edit.value.toInt());
            } else {
                FAIL() << "Unexpected editor for column " << column;
            }
            delegate->setModelData(editor.get(), &model, index);
            saved = true;
        } else {
            saved = model.setData(index, edit.value, Qt::EditRole);
        }
        if (direct && saved) {
            QFile current(path);
            ASSERT_TRUE(current.open(QIODevice::ReadOnly));
            lastWritten = current.readAll();
        }
        ASSERT_TRUE(saved);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        const auto actual = model.data(index, Qt::EditRole);
        if (edit.column == ColumnCache::COLUMN_LIBRARYTABLE_RATING) {
            EXPECT_EQ(actual.value<StarRating>().starCount(), 5);
        } else {
            EXPECT_EQ(actual.toString(), edit.value.toString()) << column;
        }
    }
    EXPECT_GE(notifications, edits.size());
    ASSERT_TRUE(query.exec(QStringLiteral("SELECT pdb_path FROM rekordbox_library WHERE id=1")));
    ASSERT_TRUE(query.next());
    const auto editedPath = query.value(0).toString();
    query.finish();
    EXPECT_EQ(editedPath == path, direct);
    QFile edited(editedPath);
    ASSERT_TRUE(edited.open(QIODevice::ReadOnly));
    const auto contents = mixxx::rekordbox::readOneLibrary(edited.readAll());
    ASSERT_TRUE(contents.valid);
    ASSERT_EQ(contents.tracks.size(), initial.tracks.size());
    EXPECT_EQ(contents.tracks[0].title, QStringLiteral("Edited title"));
    EXPECT_EQ(contents.tracks[0].artist, QStringLiteral("Edited artist"));
    EXPECT_EQ(contents.tracks[0].genre, QStringLiteral("Edited genre"));
    EXPECT_EQ(contents.tracks[0].album, QStringLiteral("Edited album"));
    EXPECT_EQ(contents.tracks[0].comment, QStringLiteral("Edited comment"));
    EXPECT_EQ(contents.tracks[0].rating, 5);
    EXPECT_EQ(contents.tracks[0].year, 2024);
    EXPECT_EQ(contents.tracks[0].trackNumber, 42);
    EXPECT_EQ(contents.tracks[1].artist, initial.tracks[1].artist);
    if (!direct) {
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        EXPECT_EQ(file.readAll(), original);
    }
}

}
