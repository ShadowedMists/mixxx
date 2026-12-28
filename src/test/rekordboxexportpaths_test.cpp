#include "library/rekordbox/exportpaths.h"
#include "library/rekordbox/mediapath.h"

#include <gtest/gtest.h>

#include <QFile>
#include <QTemporaryDir>

namespace {

TEST(RekordboxExportPaths, PlansArtistAndAlbumMoves) {
    using namespace mixxx::rekordbox;
    const auto path = QStringLiteral("/Contents/Artist/Album/song.mp3");
    EXPECT_EQ(renamedMediaPath(path, true, QStringLiteral("Artist"), QStringLiteral("New")),
            QStringLiteral("/Contents/New/Album/song.mp3"));
    EXPECT_EQ(renamedMediaPath(path, false, QStringLiteral("Album"), QString()),
            QStringLiteral("/Contents/Artist/UnknownAlbum/song.mp3"));
    EXPECT_EQ(mediaFolderName(QStringLiteral("A/B:*"), true), QStringLiteral("A_B__"));
    EXPECT_EQ(mediaFolderName(QStringLiteral("CON"), true), QStringLiteral("_CON"));
    EXPECT_TRUE(renamedMediaPath(path, true, QStringLiteral("Wrong"), QStringLiteral("New")).isEmpty());
    EXPECT_TRUE(renamedMediaPath(QStringLiteral("/Contents/../Album/song.mp3"), true,
            QStringLiteral(".."), QStringLiteral("New")).isEmpty());
    EXPECT_TRUE(renamedMediaPath(QStringLiteral("/Music/song.mp3"), true, {}, QStringLiteral("New")).isEmpty());
}

TEST(RekordboxExportPaths, RejectsPathsOutsideDevice) {
    using namespace mixxx::rekordbox;
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QDir root(temp.path());
    ASSERT_TRUE(root.mkpath(QStringLiteral("Contents/Artist/Album")));
    EXPECT_TRUE(isDeviceMediaPath(root, QStringLiteral("/Contents/Artist/Album/new.mp3")));
    EXPECT_FALSE(isDeviceMediaPath(root, QStringLiteral("/../outside.mp3")));
}

TEST(RekordboxExportPaths, SanitizesWindowsNamesAndUnicode) {
    using namespace mixxx::rekordbox;
    EXPECT_EQ(mediaFolderName(QStringLiteral("  con.txt  "), true), QStringLiteral("_con.txt"));
    EXPECT_EQ(mediaFolderName(QStringLiteral("LPT9."), false), QStringLiteral("_LPT9"));
    EXPECT_EQ(mediaFolderName(QStringLiteral(" ... "), false), QString());
    EXPECT_EQ(mediaFolderName(QStringLiteral("Björk 東京"), true), QStringLiteral("Björk 東京"));
    EXPECT_EQ(mediaFolderName(QStringLiteral("a/b\\c:*?"), true), QStringLiteral("a_b_c___"));
    EXPECT_EQ(mediaFolderName({}, true), QStringLiteral("UnknownArtist"));
    EXPECT_EQ(mediaFolderName({}, false), QStringLiteral("UnknownAlbum"));
}

TEST(RekordboxExportPaths, RejectsUnsafeOrAmbiguousMoves) {
    using namespace mixxx::rekordbox;
    const auto path = QStringLiteral("/Contents/Artist/Album/song.mp3");
    EXPECT_TRUE(renamedMediaPath(path, true, QStringLiteral("Artist"),
            QString(QChar::Null)).isEmpty());
    EXPECT_TRUE(renamedMediaPath(QStringLiteral("/Contents/Artist/Album/../song.mp3"),
            true, QStringLiteral("Artist"), QStringLiteral("Other")).isEmpty());
    EXPECT_TRUE(renamedMediaPath(path, true, QStringLiteral("Artist"),
            QStringLiteral("Artist")).isEmpty());
    EXPECT_EQ(renamedMediaPath(path, true, QStringLiteral("Artist"), QStringLiteral("ARTIST")),
            QStringLiteral("/Contents/ARTIST/Album/song.mp3"));
}

TEST(RekordboxExportPaths, AcceptsChildrenOfVolumeRoot) {
    using namespace mixxx::rekordbox;
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QDir root(QFileInfo(temp.path()).absoluteDir().rootPath());
    const auto relative = root.relativeFilePath(temp.path()) + QStringLiteral("/new.mp3");
    EXPECT_TRUE(isDeviceMediaPath(root, relative));
}

TEST(RekordboxExportPaths, ResolvesMediaAndAnalysisPathsRelativeToDevice) {
    using mixxx::rekordbox::resolveOneLibraryPath;
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QDir root(temp.path());
    EXPECT_EQ(resolveOneLibraryPath(root, QStringLiteral("/Contents/song.mp3")),
            root.filePath(QStringLiteral("Contents/song.mp3")));
    EXPECT_EQ(resolveOneLibraryPath(root, QStringLiteral("PIONEER/analysis.dat")),
            root.filePath(QStringLiteral("PIONEER/analysis.dat")));
    for (const auto& path : {QString(), QStringLiteral("/"), QStringLiteral("//other/file"),
                 QStringLiteral("/../outside"), QStringLiteral("PIONEER/../../outside")}) {
        EXPECT_TRUE(resolveOneLibraryPath(root, path).isEmpty()) << path.toStdString();
    }
}

TEST(RekordboxExportPaths, DetectsFormatsIndependently) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QDir root(temp.path());
    const auto folder = QStringLiteral("PIONEER/rekordbox/");
    ASSERT_TRUE(root.mkpath(folder));
    const auto legacy = root.filePath(folder + QStringLiteral("export.pdb"));
    const auto modern = root.filePath(folder + QStringLiteral("exportLibrary.db"));
    const auto empty = mixxx::rekordbox::findExportPaths(root);
    EXPECT_TRUE(empty.legacy.isEmpty());
    EXPECT_TRUE(empty.oneLibrary.isEmpty());
    ASSERT_TRUE(QFile(modern).open(QIODevice::WriteOnly));
    const auto oneOnly = mixxx::rekordbox::findExportPaths(root);
    EXPECT_TRUE(oneOnly.legacy.isEmpty());
    EXPECT_EQ(modern, oneOnly.oneLibrary);
    ASSERT_TRUE(QFile(legacy).open(QIODevice::WriteOnly));
    const auto dual = mixxx::rekordbox::findExportPaths(root);
    EXPECT_EQ(legacy, dual.legacy);
    EXPECT_EQ(modern, dual.oneLibrary);
}

TEST(RekordboxExportPaths, IgnoresDirectoriesAndFindsHiddenLegacyExport) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QDir root(temp.path());
    ASSERT_TRUE(root.mkpath(QStringLiteral("PIONEER/rekordbox/export.pdb")));
    ASSERT_TRUE(root.mkpath(QStringLiteral("PIONEER/rekordbox/exportLibrary.db")));
    ASSERT_TRUE(root.mkpath(QStringLiteral(".PIONEER/rekordbox")));
    const auto path = root.filePath(QStringLiteral(".PIONEER/rekordbox/export.pdb"));
    ASSERT_TRUE(QFile(path).open(QIODevice::WriteOnly));
    const auto paths = mixxx::rekordbox::findExportPaths(root);
    EXPECT_EQ(path, paths.legacy);
    EXPECT_TRUE(paths.oneLibrary.isEmpty());
}

}
