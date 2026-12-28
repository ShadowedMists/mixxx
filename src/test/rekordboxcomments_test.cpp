#include <gtest/gtest.h>
#include <algorithm>
#include <iostream>
#include <limits>

#include <QFile>
#include <QEventLoop>
#include <QFutureWatcher>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QSemaphore>
#include <QThread>
#include <QTimer>
#include <QtConcurrentRun>
#include <QtEndian>
#include <rekordbox_pdb.h>

#include "library/rekordbox/commentlab.h"
#include "util/db/dbconnectionpooled.h"
#include "util/db/dbconnectionpooler.h"

namespace {
using namespace mixxx::rekordbox;

QByteArray exampleDatabase(bool emptyComment = false) {
    constexpr int page = 4096;
    QByteArray data(page * 2, 0);
    auto put32 = [&](int pos, quint32 value) {
        qToLittleEndian(value, data.data() + pos);
    };
    auto put16 = [&](int pos, quint16 value) {
        qToLittleEndian(value, data.data() + pos);
    };
    put32(4, page);
    put32(8, 1);
    put32(36, 1);
    put32(40, 1);
    put32(page + 4, 1);
    put32(page + 24, 2 | (2 << 13));
    put16(page + 30, 384);
    put16(page * 2 - 4, 3);
    for (int i = 0; i < 2; ++i) {
        const int row = page + 40 + i * 192;
        put16(page * 2 - 6 - 2 * i, i * 192);
        put32(row + 72, 10 + i);
        int pos = 136;
        for (int j = 0; j <= 20; ++j) {
            put16(row + 94 + 2 * j, pos);
            const QByteArray text = j == 16 && !emptyComment ? "FAST" : j == 17 ? "Demo" : "";
            data[row + pos++] = char(text.size() * 2 + 3);
            data.replace(row + pos, text.size(), text);
            pos += text.size();
        }
    }
    return data;
}

TEST(RekordboxComments, ResizeAndRestore) {
    const auto source = exampleDatabase();
    ASSERT_EQ(readComments(source).size(), 2);
    const auto longer = QStringLiteral("FAST - 16 BARS");
    EXPECT_TRUE(editComment(source, 10, longer, false).isEmpty());
    EXPECT_TRUE(editComment(source, 10, QString(100, QChar('A')), true).isEmpty());
    const auto edited = editComment(source, 10, longer, true);
    ASSERT_FALSE(edited.isEmpty());
    EXPECT_EQ(readComments(edited).value(10).comment, longer);
    EXPECT_EQ(editComment(edited, 10, QStringLiteral("FAST"), true), source);
}

TEST(RekordboxComments, RejectUnsupportedValuesWithoutChangingOtherTracks) {
    const auto source = exampleDatabase();
    const auto cleared = editComment(source, 10, QString(), true);
    ASSERT_FALSE(cleared.isEmpty());
    EXPECT_TRUE(readComments(cleared).value(10).comment.isEmpty());
    EXPECT_EQ(editComment(cleared, 10, QStringLiteral("FAST"), true), source);
    const auto unicode = QString::fromUtf8("Entrée 🎵");
    const auto international = editComment(source, 10, unicode, true);
    ASSERT_FALSE(international.isEmpty());
    EXPECT_EQ(readComments(international).value(10).comment, unicode);
    EXPECT_EQ(editComment(international, 10, QStringLiteral("FAST"), true), source);
    EXPECT_TRUE(editComment(source, 10, QString(QChar(0xd800)), true).isEmpty());
    EXPECT_TRUE(editComment(source, 999, QStringLiteral("INTRO"), true).isEmpty());
    const auto edited = editComment(source, 10, QStringLiteral("INTRO"), true);
    ASSERT_FALSE(edited.isEmpty());
    EXPECT_EQ(readComments(edited).value(11).comment, QStringLiteral("FAST"));
    const auto second = editComment(edited, 11, QStringLiteral("OUTRO"), true);
    ASSERT_FALSE(second.isEmpty());
    EXPECT_EQ(readComments(second).value(10).comment, QStringLiteral("INTRO"));
    EXPECT_EQ(readComments(second).value(11).comment, QStringLiteral("OUTRO"));
}

TEST(RekordboxComments, RatingEditsOnlyTheSelectedByte) {
    const auto source = exampleDatabase();
    EXPECT_TRUE(editRating(source, 10, 0, 5, false).isEmpty());
    EXPECT_TRUE(editRating(source, 10, 0, 6, true).isEmpty());
    EXPECT_TRUE(editRating(source, 10, 0, -1, true).isEmpty());
    EXPECT_TRUE(editRating(source, 10, 3, 5, true).isEmpty());
    EXPECT_TRUE(editRating(source, 999, 0, 5, true).isEmpty());
    const auto edited = editRating(source, 10, 0, 5, true);
    auto expected = source;
    expected[4096 + 40 + 0x59] = char(5);
    ASSERT_EQ(edited, expected);
    EXPECT_EQ(editRating(edited, 10, 5, 0, true), source);
}

TEST(RekordboxComments, YearEditsOnlyTheSelectedWord) {
    const auto source = exampleDatabase();
    const auto edited = editYear(source, 10, 0, 2024, true);
    auto expected = source;
    qToLittleEndian<quint16>(2024, expected.data() + 4096 + 40 + 0x50);
    ASSERT_EQ(edited, expected);
    EXPECT_EQ(editYear(edited, 10, 2024, 0, true), source);
    EXPECT_TRUE(editYear(source, 10, 0, 10000, true).isEmpty());
    EXPECT_TRUE(editYear(source, 10, 1999, 2024, true).isEmpty());
    EXPECT_TRUE(editYear(source, 10, 0, 2024, false).isEmpty());
    auto unknown = source;
    qToLittleEndian<quint16>(65535, unknown.data() + 4096 + 40 + 0x50);
    EXPECT_EQ(editYear(unknown, 10, 65535, 2024, true), expected);
}

TEST(RekordboxComments, TrackNumberEditsOnlyTheSelectedDword) {
    const auto source = exampleDatabase();
    auto expected = source;
    qToLittleEndian<quint32>(123456, expected.data() + 4096 + 40 + 0x34);
    const auto edited = editTrackNumber(source, 10, 0, 123456, true);
    ASSERT_EQ(edited, expected);
    EXPECT_EQ(editTrackNumber(edited, 10, 123456, 0, true), source);
    EXPECT_TRUE(editTrackNumber(source, 10, 0, -1, true).isEmpty());
    EXPECT_TRUE(editTrackNumber(source, 10, 1, 2, true).isEmpty());
    EXPECT_TRUE(editTrackNumber(source, 10, 0, 1, false).isEmpty());
}

TEST(RekordboxComments, ReferencesEditExistingOrExclusiveNames) {
    auto source = exampleDatabase();
    source.append(QByteArray(4096 * 2, 0));
    auto put32 = [&](int pos, quint32 value) { qToLittleEndian(value, source.data() + pos); };
    auto put16 = [&](int pos, quint16 value) { qToLittleEndian(value, source.data() + pos); };
    put32(8, 3);
    for (int i = 2; i <= 3; ++i) {
        const int table = 28 + (i - 1) * 16;
        const int page = i * 4096;
        put32(table, i == 2 ? 1 : 2);
        put32(table + 8, i);
        put32(table + 12, i);
        put32(page + 4, i);
        put32(page + 8, i == 2 ? 1 : 2);
        put32(page + 24, 2 | (2 << 13));
        put16(page + 30, 64);
        put16(page + 4092, 3);
        for (int j = 0; j < 2; ++j) {
            const int row = page + 40 + j * 32;
            put16(page + 4090 - 2 * j, j * 32);
            if (i == 3) {
                put16(row, 0x60);
                put32(row + 4, j + 1);
                source[row + 8] = 3;
                source[row + 9] = 10;
            } else {
                put32(row, j + 1);
            }
            const int start = row + (i == 3 ? 10 : 4);
            source[start] = 9;
            source.replace(start + 1, 3, j == 0 ? "One" : "Two");
        }
    }
    const int row = 4096 + 40;
    put32(row + 0x3c, 1);
    put32(row + 0x44, 1);
    for (auto field : {ReferenceField::Artist, ReferenceField::Genre}) {
        const auto edited = editReference(source, 10, field, QStringLiteral("One"), QStringLiteral("Two"), true);
        auto expected = source;
        qToLittleEndian<quint32>(2, expected.data() + row + (field == ReferenceField::Artist ? 0x44 : 0x3c));
        ASSERT_EQ(edited, expected);
          EXPECT_TRUE(editReference(source, 10, field, QStringLiteral("One"), QString(80, QChar('X')), true).isEmpty());
        EXPECT_TRUE(editReference(source, 10, field, QStringLiteral("Wrong"), QStringLiteral("Two"), true).isEmpty());
          const int name = (field == ReferenceField::Artist ? 3 : 2) * 4096 +
                  40 + (field == ReferenceField::Artist ? 10 : 4);
          auto renamed = source;
          renamed[name] = 5;
          renamed[name + 1] = 'X';
          renamed[name + 2] = 0;
          renamed[name + 3] = 0;
          EXPECT_EQ(editReference(source, 10, field, QStringLiteral("One"), QStringLiteral("X"), true), renamed);
          const auto expanded = editReference(source, 10, field, QStringLiteral("One"), QStringLiteral("New name"), true);
          ASSERT_FALSE(expanded.isEmpty());
          EXPECT_EQ(editReference(expanded, 10, field, QStringLiteral("New name"), QStringLiteral("One"), true),
                  source);
          auto shared = source;
          qToLittleEndian<quint32>(1, shared.data() + row + 192 +
                  (field == ReferenceField::Artist ? 0x44 : 0x3c));
          EXPECT_TRUE(editReference(shared, 10, field, QStringLiteral("One"), QStringLiteral("X"), true).isEmpty());
          if (field == ReferenceField::Artist) {
              auto indexed = source;
              const int artist = 3 * 4096 + 40;
              indexed.replace(artist + 8, 10, QByteArray(10, 0));
              indexed[artist + 8] = 9;
              indexed.replace(artist + 9, 3, "ONE");
              indexed[artist + 12] = 13;
              indexed[artist + 13] = 9;
              indexed.replace(artist + 14, 3, "One");
              auto switched = indexed;
              qToLittleEndian<quint32>(2, switched.data() + row + 0x44);
              EXPECT_EQ(editReference(indexed, 10, field, QStringLiteral("One"), QStringLiteral("Two"), true),
                      switched);
              EXPECT_TRUE(editReference(indexed, 10, field, QStringLiteral("One"), QStringLiteral("X"), true).isEmpty());
              shared = source;
              qToLittleEndian<quint32>(1, shared.data() + row + 0x0c);
              EXPECT_TRUE(editReference(shared, 10, field, QStringLiteral("One"), QStringLiteral("X"), true).isEmpty());
          }
    }
}

TEST(RekordboxComments, TitleResizePreservesOtherFields) {
    const auto source = exampleDatabase();
    const auto edited = editTitle(source, 10, QStringLiteral("Demo Extended"), true);
    ASSERT_FALSE(edited.isEmpty());
    EXPECT_EQ(readComments(edited).value(10).title, QStringLiteral("Demo Extended"));
    EXPECT_EQ(readComments(edited).value(10).comment, QStringLiteral("FAST"));
    EXPECT_EQ(readComments(edited).value(11), readComments(source).value(11));
    EXPECT_EQ(editTitle(edited, 10, QStringLiteral("Demo"), true), source);
    EXPECT_TRUE(editTitle(source, 10, QString(), true).isEmpty());
    EXPECT_TRUE(editTitle(source, 10, QString(126, QChar('X')), true).isEmpty());
    EXPECT_TRUE(editTitle(source, 10, QStringLiteral("New"), false).isEmpty());
    const auto noComment = exampleDatabase(true);
    const auto renamed = editTitle(noComment, 10, QStringLiteral("New Title"), true);
    ASSERT_FALSE(renamed.isEmpty());
    EXPECT_EQ(readComments(renamed).value(10).title, QStringLiteral("New Title"));
    EXPECT_TRUE(readComments(renamed).value(10).comment.isEmpty());
    EXPECT_EQ(editTitle(renamed, 10, QStringLiteral("Demo"), true), noComment);
    const auto unicode = QString::fromUtf8("Café 🎵");
    const auto international = editTitle(source, 10, unicode, true);
    ASSERT_FALSE(international.isEmpty());
    EXPECT_EQ(readComments(international).value(10).title, unicode);
    EXPECT_EQ(editTitle(international, 10, QStringLiteral("Demo"), true), source);
    EXPECT_TRUE(editTitle(source, 10, QString(QChar(0xd800)), true).isEmpty());
}

TEST(RekordboxComments, LegacyMediaPathSupportsUnicodeWithinRowCapacity) {
    auto source = exampleDatabase();
    constexpr int page = 4096;
    constexpr int row = page + 40;
    qToLittleEndian<quint32>(1 | (1 << 13), source.data() + page + 24);
    qToLittleEndian<quint16>(400, source.data() + page + 30);
    qToLittleEndian<quint16>(1, source.data() + page + 4092);
    std::fill(source.begin() + row + 136, source.begin() + page + 440, 0);
    int pos = 136;
    for (int i = 0; i <= 20; ++i) {
        qToLittleEndian<quint16>(pos, source.data() + row + 94 + 2 * i);
        const QByteArray value = i == 20 ? "/Contents/A/B/x.mp3" : "";
        source[row + pos++] = char(2 * (value.size() + 1) + 1);
        source.replace(row + pos, value.size(), value);
        pos += value.size();
    }
    const auto oldPath = QStringLiteral("/Contents/A/B/x.mp3");
    const auto newPath = QString::fromUtf8("/Contents/Björk & Co./Álbum — 東京/x.mp3");
    ASSERT_EQ(legacyMediaPath(source, 10), oldPath);
    const auto edited = editLegacyMediaPath(source, 10, oldPath, newPath);
    ASSERT_FALSE(edited.isEmpty());
    EXPECT_EQ(legacyMediaPath(edited, 10), newPath);
    EXPECT_EQ(readComments(edited), readComments(source));
    EXPECT_EQ(editLegacyMediaPath(edited, 10, newPath, oldPath), source);
    EXPECT_TRUE(editLegacyMediaPath(source, 10, QStringLiteral("/wrong"), newPath).isEmpty());
    EXPECT_TRUE(editLegacyMediaPath(source, 10, oldPath, QString(500, QChar('X'))).isEmpty());
    EXPECT_TRUE(editLegacyMediaPath(source, 10, oldPath, QStringLiteral("/Contents/../x.mp3")).isEmpty());
}

TEST(RekordboxComments, RealExportLegacyMediaPaths) {
    const auto path = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_SNAPSHOT");
    if (path.isEmpty()) {
        GTEST_SKIP() << "No local export snapshot supplied";
    }
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto source = file.readAll();
    const auto rows = readComments(source);
    ASSERT_FALSE(rows.isEmpty());
    int accepted = 0;
    int examined = 0;
    for (auto it = rows.cbegin(); it != rows.cend() && examined < 30; ++it, ++examined) {
        const auto previous = legacyMediaPath(source, it.key());
        const auto slash = std::max(previous.lastIndexOf(QLatin1Char('/')),
                previous.lastIndexOf(QLatin1Char('\\')));
        if (slash < 0) {
            continue;
        }
        const auto next = previous.left(slash + 1) + QString::fromUtf8("É & 東京.mp3");
        const auto edited = editLegacyMediaPath(source, it.key(), previous, next);
        if (edited.isEmpty()) {
            continue;
        }
        ++accepted;
        EXPECT_EQ(legacyMediaPath(edited, it.key()), next);
        EXPECT_EQ(readComments(edited), rows);
        EXPECT_EQ(edited.size(), source.size());
    }
    EXPECT_GT(accepted, 0) << "Examined " << examined << " rows";
    std::cout << "Legacy path edits accepted: " << accepted << "/" << examined << std::endl;
}

TEST(RekordboxComments, RealExportSnapshot) {
    const auto path = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_SNAPSHOT");
    if (path.isEmpty()) {
        GTEST_SKIP() << "No local export snapshot supplied";
    }
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto source = file.readAll();
    const auto rows = readComments(source);
    ASSERT_EQ(rows.size(), 234);
    const auto genre = editReference(source, 142, ReferenceField::Genre,
            QStringLiteral("Zouk"), QStringLiteral("Full Mix"), true);
    const auto artist = editReference(source, 124, ReferenceField::Artist,
            QStringLiteral("Pitbull, T-Pain & Sean Paul, T-Pain, Sean Paul"),
            QStringLiteral("DJ FAB"), true);
    ASSERT_FALSE(genre.isEmpty());
    ASSERT_FALSE(artist.isEmpty());
    EXPECT_EQ(readComments(genre), rows);
    EXPECT_EQ(readComments(artist), rows);
    EXPECT_EQ(editReference(genre, 142, ReferenceField::Genre,
                      QStringLiteral("Full Mix"), QStringLiteral("Zouk"), true),
            source);
    EXPECT_EQ(editReference(artist, 124, ReferenceField::Artist,
                      QStringLiteral("DJ FAB"),
                      QStringLiteral("Pitbull, T-Pain & Sean Paul, T-Pain, Sean Paul"), true),
            source);
    const auto album = editReference(source, 7, ReferenceField::Album,
            QStringLiteral("Say My Name"), QStringLiteral("Sensualidad"), true);
    ASSERT_FALSE(album.isEmpty());
    EXPECT_EQ(editReference(album, 7, ReferenceField::Album,
                      QStringLiteral("Sensualidad"), QStringLiteral("Say My Name"), true),
            source);
    bool titleEdited = false;
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        const auto edited = editTitle(source, it.key(), QStringLiteral("Test Title"), true);
        if (!edited.isEmpty()) {
            EXPECT_EQ(readComments(edited).value(it.key()).title, QStringLiteral("Test Title"));
            titleEdited = true;
            break;
        }
    }
    EXPECT_TRUE(titleEdited);
    bool unicodeTitle = false;
    bool unicodeComment = false;
    int nonAsciiTitles = 0;
    const auto international = QString::fromUtf8("Música 🎵");
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        if (!unicodeTitle && std::any_of(it->title.cbegin(), it->title.cend(),
                                     [](QChar c) { return c.unicode() > 127; })) {
            ++nonAsciiTitles;
            const auto changed = editTitle(source, it.key(), international, true);
            if (!changed.isEmpty()) {
                EXPECT_EQ(readComments(changed).value(it.key()).title, international);
                EXPECT_EQ(editTitle(changed, it.key(), it->title, true), source);
                unicodeTitle = true;
            }
        }
        if (!unicodeComment) {
            const auto changed = editComment(source, it.key(), international, true);
            if (!changed.isEmpty()) {
                EXPECT_EQ(readComments(changed).value(it.key()).comment, international);
                EXPECT_EQ(editComment(changed, it.key(), it->comment, true), source);
                unicodeComment = true;
            }
        }
        if (unicodeTitle && unicodeComment) {
            break;
        }
    }
    EXPECT_TRUE(unicodeTitle) << "Non-ASCII titles examined: " << nonAsciiTitles;
    EXPECT_TRUE(unicodeComment);
}

TEST(RekordboxComments, RealExportStringCorpus) {
    const auto snapshot = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_SNAPSHOT");
    if (snapshot.isEmpty()) {
        GTEST_SKIP() << "No local export snapshot supplied";
    }
    QFile file(snapshot);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto source = file.readAll();
    const auto rows = readComments(source);
    ASSERT_EQ(rows.size(), 234);
    int titleEdits = 0;
    int commentEdits = 0;
    const auto value = QString::fromUtf8("Intro – música 🎵");
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        for (bool title : {false, true}) {
            const auto edited = title ? editTitle(source, it.key(), value, true)
                                      : editComment(source, it.key(), value, true);
            if (edited.isEmpty()) {
                continue;
            }
            const auto pageStart = it->rowOffset / 4096 * 4096;
            ASSERT_EQ(edited.size(), source.size());
            EXPECT_EQ(edited.left(pageStart), source.left(pageStart)) << it.key();
            EXPECT_EQ(edited.mid(pageStart + 4096), source.mid(pageStart + 4096)) << it.key();
            const auto actual = readComments(edited);
            ASSERT_EQ(actual.size(), rows.size()) << it.key();
            for (auto row = rows.cbegin(); row != rows.cend(); ++row) {
                EXPECT_EQ(actual.value(row.key()).title,
                        title && row.key() == it.key() ? value : row->title) << row.key();
                EXPECT_EQ(actual.value(row.key()).comment,
                        !title && row.key() == it.key() ? value : row->comment) << row.key();
            }
            if (title) {
                ++titleEdits;
            } else {
                ++commentEdits;
            }
        }
    }
    EXPECT_GT(titleEdits, 0);
    EXPECT_GT(commentEdits, 0);
    std::cout << "Validated title edits: " << titleEdits
              << ", comment edits: " << commentEdits << std::endl;
}

TEST(RekordboxComments, RealExportNumericCorpus) {
    const auto snapshot = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_SNAPSHOT");
    if (snapshot.isEmpty()) {
        GTEST_SKIP() << "No local export snapshot supplied";
    }
    QFile file(snapshot);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto source = file.readAll();
    const auto rows = readComments(source);
    ASSERT_EQ(rows.size(), 234);
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        const auto row = it->rowOffset;
        ASSERT_GE(row, 0);
        ASSERT_LT(row + 0x5a, source.size());
        const int rating = quint8(source.at(row + 0x59));
        const int year = qFromLittleEndian<quint16>(source.constData() + row + 0x50);
        const auto number = qFromLittleEndian<quint32>(source.constData() + row + 0x34);
        ASSERT_LE(rating, 5);
        ASSERT_TRUE(year <= 9999 || year == 65535);
        ASSERT_LE(number, quint32(std::numeric_limits<int>::max()));
        auto expected = source;
        const int nextRating = (rating + 1) % 6;
        expected[row + 0x59] = char(nextRating);
        ASSERT_EQ(editRating(source, it.key(), rating, nextRating, true), expected) << it.key();
        expected = source;
        const int nextYear = year == 2024 ? 2025 : 2024;
        qToLittleEndian<quint16>(quint16(nextYear), expected.data() + row + 0x50);
        ASSERT_EQ(editYear(source, it.key(), year, nextYear, true), expected) << it.key();
        expected = source;
        const int nextNumber = number == 12 ? 13 : 12;
        qToLittleEndian<quint32>(quint32(nextNumber), expected.data() + row + 0x34);
        ASSERT_EQ(editTrackNumber(source, it.key(), int(number), nextNumber, true), expected)
                << it.key();
    }
}

TEST(RekordboxComments, RealExportReferenceCorpus) {
    const auto snapshot = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_SNAPSHOT");
    if (snapshot.isEmpty()) {
        GTEST_SKIP() << "No local export snapshot supplied";
    }
    QFile file(snapshot);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto source = file.readAll();
    const auto rows = readComments(source);
    ASSERT_EQ(rows.size(), 234);
    using Pdb = rekordbox_pdb_t;
    const auto decodeName = [](Pdb::device_sql_string_t* field) {
        if (auto* text = dynamic_cast<Pdb::device_sql_short_ascii_t*>(field->body())) {
            return QString::fromStdString(text->text());
        }
        if (auto* text = dynamic_cast<Pdb::device_sql_long_ascii_t*>(field->body())) {
            return QString::fromStdString(text->text());
        }
        const auto raw = static_cast<Pdb::device_sql_long_utf16le_t*>(field->body())->text();
        QString result;
        for (size_t i = 0; i + 1 < raw.size(); i += 2) {
            result += QChar(qFromLittleEndian<quint16>(raw.data() + i));
        }
        return result;
    };
    QMap<quint32, QString> artists, genres, albums;
    {
        kaitai::kstream stream(source.toStdString());
        Pdb db(&stream);
        for (auto* table : *db.tables()) {
            const auto type = table->type();
            if (type != Pdb::PAGE_TYPE_ARTISTS && type != Pdb::PAGE_TYPE_GENRES &&
                    type != Pdb::PAGE_TYPE_ALBUMS) {
                continue;
            }
            auto* ref = table->first_page();
            QSet<quint32> visited;
            for (;;) {
                const auto index = ref->index();
                ASSERT_LT(index, source.size() / 4096);
                ASSERT_FALSE(visited.contains(index));
                visited.insert(index);
                auto* page = ref->body();
                ASSERT_EQ(page->type(), type);
                if (page->is_data_page()) {
                    for (auto* group : *page->row_groups()) {
                        for (auto* row : *group->rows()) {
                            if (!row->present()) {
                                continue;
                            }
                            if (type == Pdb::PAGE_TYPE_ARTISTS) {
                                auto* item = static_cast<Pdb::artist_row_t*>(row->body());
                                artists.insert(item->id(), decodeName(item->name()));
                            } else if (type == Pdb::PAGE_TYPE_GENRES) {
                                auto* item = static_cast<Pdb::genre_row_t*>(row->body());
                                genres.insert(item->id(), decodeName(item->name()));
                            } else {
                                auto* item = static_cast<Pdb::album_row_t*>(row->body());
                                albums.insert(item->id(), decodeName(item->name()));
                            }
                        }
                    }
                }
                if (index == table->last_page()->index()) {
                    break;
                }
                ref = page->next_page();
            }
        }
    }
    for (auto field : {ReferenceField::Artist, ReferenceField::Genre, ReferenceField::Album}) {
        const auto& names = field == ReferenceField::Artist ? artists
                : field == ReferenceField::Genre ? genres : albums;
        const int offset = field == ReferenceField::Artist ? 0x44
                : field == ReferenceField::Genre ? 0x3c : 0x40;
        QMap<QString, int> counts;
        for (const auto& name : names) {
            ++counts[name];
        }
        ASSERT_FALSE(counts.contains(QStringLiteral("~")));
        bool renamedOne = false;
        int checked = 0;
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            const auto pos = it->rowOffset + offset;
            const auto oldId = qFromLittleEndian<quint32>(source.constData() + pos);
            const auto previous = names.value(oldId);
            if (previous.isEmpty()) {
                continue;
            }
            if (!renamedOne) {
                const auto renamed = editReference(source, it.key(), field, previous,
                        QStringLiteral("~"), true);
                if (!renamed.isEmpty()) {
                    const auto other = std::find_if(names.cbegin(), names.cend(),
                            [&](const QString& name) { return !name.isEmpty() && name != previous && counts.value(name) == 1; });
                    ASSERT_NE(other, names.cend());
                    ASSERT_FALSE(editReference(renamed, it.key(), field, QStringLiteral("~"),
                            other.value(), true).isEmpty());
                    renamedOne = true;
                }
            }
            auto next = names.cbegin();
            while (next != names.cend() &&
                    (next.value().isEmpty() || next.value() == previous || counts.value(next.value()) != 1)) {
                ++next;
            }
            ASSERT_NE(next, names.cend());
            auto expected = source;
            qToLittleEndian<quint32>(next.key(), expected.data() + pos);
            ASSERT_EQ(editReference(source, it.key(), field, previous, next.value(), true), expected)
                    << it.key();
            ++checked;
        }
        ASSERT_TRUE(renamedOne) << int(field);
        EXPECT_GT(checked, 0);
        std::cout << "Reference field " << int(field) << ": " << checked << " tracks" << std::endl;
    }
}

TEST(RekordboxComments, RealExportWriteWorkflow) {
    const auto snapshot = qEnvironmentVariable("MIXXX_TEST_REKORDBOX_SNAPSHOT");
    if (snapshot.isEmpty()) {
        GTEST_SKIP() << "No local export snapshot supplied";
    }
    QFile input(snapshot);
    ASSERT_TRUE(input.open(QIODevice::ReadOnly));
    const auto source = input.readAll();
    const auto rows = readComments(source);
    ASSERT_EQ(rows.size(), 234);
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const auto path = folder.filePath(QStringLiteral("export.pdb"));
    QFile output(path);
    ASSERT_TRUE(output.open(QIODevice::WriteOnly));
    ASSERT_EQ(output.write(source), source.size());
    output.close();
    const auto connection = QStringLiteral("real-export-test");
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TABLE rekordbox_library "
                "(id INTEGER PRIMARY KEY, rb_id INTEGER, title TEXT, comment TEXT, "
                "artist TEXT, genre TEXT, album TEXT DEFAULT '', rating INTEGER, year INTEGER DEFAULT 0, "
                "tracknumber TEXT DEFAULT '0', pdb_path TEXT)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library "
                "(id, rb_id, title, comment, artist, genre, rating, pdb_path) VALUES (1,142,?,?, '', 'Zouk',0,?), (2,124,?,?, 'Pitbull, T-Pain & Sean Paul, T-Pain, Sean Paul','',0,?)"));
        query.addBindValue(rows.value(142).title);
        query.addBindValue(rows.value(142).comment);
        query.addBindValue(path);
        query.addBindValue(rows.value(124).title);
        query.addBindValue(rows.value(124).comment);
        query.addBindValue(path);
        ASSERT_TRUE(query.exec());
        const auto backups = folder.filePath(QStringLiteral("backups"));
        const WriteTarget target{path, [] { return true; }};
        QString error;
        ASSERT_EQ(saveInlineReference(db, 1, ReferenceField::Genre, QStringLiteral("Zouk"),
                          QStringLiteral("Full Mix"), backups, true, target, &error),
                path) << error.toStdString();
        ASSERT_EQ(saveInlineReference(db, 2, ReferenceField::Artist,
                          QStringLiteral("Pitbull, T-Pain & Sean Paul, T-Pain, Sean Paul"),
                          QStringLiteral("DJ FAB"), backups, true, target, &error),
                path) << error.toStdString();
        ASSERT_TRUE(output.open(QIODevice::ReadOnly));
        const auto edited = output.readAll();
        output.close();
        EXPECT_EQ(readComments(edited), rows);
        const auto undoArtist = editReference(edited, 124, ReferenceField::Artist,
                QStringLiteral("DJ FAB"),
                QStringLiteral("Pitbull, T-Pain & Sean Paul, T-Pain, Sean Paul"), true);
        EXPECT_EQ(editReference(undoArtist, 142, ReferenceField::Genre,
                          QStringLiteral("Full Mix"), QStringLiteral("Zouk"), true),
                source);
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
        quint32 titleId = 0;
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            if (it.key() != 142 && it.key() != 124 &&
                    !editTitle(edited, it.key(), QStringLiteral("Test Title"), true).isEmpty()) {
                titleId = it.key();
                break;
            }
        }
        ASSERT_NE(titleId, 0u);
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library "
                "(id,rb_id,title,comment,pdb_path) VALUES (3,?,?,?,?)"));
        query.addBindValue(titleId);
        query.addBindValue(rows.value(titleId).title);
        query.addBindValue(rows.value(titleId).comment);
        query.addBindValue(path);
        ASSERT_TRUE(query.exec());
        const auto expectedTitle = editTitle(edited, titleId, QStringLiteral("Test Title"), true);
        ASSERT_EQ(saveInlineTitle(db, 3, rows.value(titleId).title, QStringLiteral("Test Title"),
                          backups, true, target, &error),
                path) << error.toStdString();
        ASSERT_TRUE(output.open(QIODevice::ReadOnly));
        EXPECT_EQ(output.readAll(), expectedTitle);
        output.close();
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
        int oldRating = -1;
        QByteArray expectedRating;
        for (int i = 0; i <= 5; ++i) {
            expectedRating = editRating(expectedTitle, titleId, i, (i + 1) % 6, true);
            if (!expectedRating.isEmpty()) {
                oldRating = i;
                break;
            }
        }
        ASSERT_GE(oldRating, 0);
        query.prepare(QStringLiteral("UPDATE rekordbox_library SET rating = ? WHERE id = 3"));
        query.addBindValue(oldRating);
        ASSERT_TRUE(query.exec());
        ASSERT_EQ(saveInlineRating(db, 3, oldRating, (oldRating + 1) % 6,
                          backups, true, target, &error),
                path) << error.toStdString();
        ASSERT_TRUE(output.open(QIODevice::ReadOnly));
        EXPECT_EQ(output.readAll(), expectedRating);
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
        output.close();
        const auto yearOffset = readComments(expectedRating).value(titleId).rowOffset + 0x50;
        const int oldYear = qFromLittleEndian<quint16>(expectedRating.constData() + yearOffset);
        const int newYear = oldYear == 2024 ? 2025 : 2024;
        query.prepare(QStringLiteral("UPDATE rekordbox_library SET year = ? WHERE id = 3"));
        query.addBindValue(oldYear);
        ASSERT_TRUE(query.exec());
        const auto expectedYear = editYear(expectedRating, titleId, oldYear, newYear, true);
        ASSERT_FALSE(expectedYear.isEmpty()) << "Track " << titleId << " year " << oldYear;
        ASSERT_EQ(saveInlineYear(db, 3, oldYear, newYear, backups, true, target, &error), path)
                << error.toStdString();
        ASSERT_TRUE(output.open(QIODevice::ReadOnly));
        EXPECT_EQ(output.readAll(), expectedYear);
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
        output.close();
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library "
                "(id,rb_id,title,album,pdb_path) VALUES (4,7,?,'Say My Name',?)"));
        query.addBindValue(readComments(expectedYear).value(7).title);
        query.addBindValue(path);
        ASSERT_TRUE(query.exec());
        const auto expectedAlbum = editReference(expectedYear, 7, ReferenceField::Album,
                QStringLiteral("Say My Name"), QStringLiteral("Sensualidad"), true);
        ASSERT_FALSE(expectedAlbum.isEmpty());
        ASSERT_EQ(saveInlineReference(db, 4, ReferenceField::Album, QStringLiteral("Say My Name"),
                          QStringLiteral("Sensualidad"), backups, true, target, &error),
                path) << error.toStdString();
        ASSERT_TRUE(output.open(QIODevice::ReadOnly));
        EXPECT_EQ(output.readAll(), expectedAlbum);
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
        output.close();
        const auto numberOffset = readComments(expectedAlbum).value(titleId).rowOffset + 0x34;
        const auto oldNumber = qFromLittleEndian<quint32>(expectedAlbum.constData() + numberOffset);
        ASSERT_LE(oldNumber, quint32(std::numeric_limits<int>::max()));
        const int newNumber = oldNumber == 12 ? 13 : 12;
        query.prepare(QStringLiteral("UPDATE rekordbox_library SET tracknumber = ? WHERE id = 3"));
        query.addBindValue(QString::number(oldNumber));
        ASSERT_TRUE(query.exec());
        const auto expectedNumber = editTrackNumber(expectedAlbum, titleId, int(oldNumber), newNumber, true);
        ASSERT_FALSE(expectedNumber.isEmpty());
        ASSERT_EQ(saveInlineTrackNumber(db, 3, int(oldNumber), newNumber, backups, true, target, &error),
                path) << error.toStdString();
        ASSERT_TRUE(output.open(QIODevice::ReadOnly));
        EXPECT_EQ(output.readAll(), expectedNumber);
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
        output.close();
        EXPECT_TRUE(saveInlineReference(db, 4, ReferenceField::Album,
                            QStringLiteral("Sensualidad"), QStringLiteral("Missing Album"),
                            backups, true, target, &error)
                            .isEmpty());
        EXPECT_FALSE(error.isEmpty());
        ASSERT_TRUE(output.open(QIODevice::ReadOnly));
        EXPECT_EQ(output.readAll(), expectedNumber);
        output.close();
        EXPECT_TRUE(saveInlineTitle(db, 3, QStringLiteral("Stale title"),
                            QStringLiteral("New title"), backups, true, target, &error)
                            .isEmpty());
        EXPECT_FALSE(error.isEmpty());
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
    }
    QSqlDatabase::removeDatabase(connection);
}

TEST(RekordboxComments, InlineWritesUseThreadLocalConnection) {
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const auto sourcePath = folder.filePath(QStringLiteral("export.pdb"));
    QFile source(sourcePath);
    const auto bytes = exampleDatabase();
    ASSERT_TRUE(source.open(QIODevice::WriteOnly));
    ASSERT_EQ(source.write(bytes), bytes.size());
    source.close();

    mixxx::DbConnection::Params params;
    params.type = QStringLiteral("QSQLITE");
    params.filePath = folder.filePath(QStringLiteral("mixxx.sqlite"));
    const auto pool = mixxx::DbConnectionPool::create(params, QStringLiteral("rekordbox-worker-test"));
    const mixxx::DbConnectionPooler mainConnection(pool);
    ASSERT_TRUE(mainConnection.isPooling());
    const QSqlDatabase db = mixxx::DbConnectionPooled(pool);
    QSqlQuery query(db);
    ASSERT_TRUE(query.exec(QStringLiteral("CREATE TABLE rekordbox_library "
            "(id INTEGER PRIMARY KEY, rb_id INTEGER, title TEXT, comment TEXT, pdb_path TEXT)")));
    query.prepare(QStringLiteral("INSERT INTO rekordbox_library VALUES(1,10,'Demo','FAST',?)"));
    query.addBindValue(sourcePath);
    ASSERT_TRUE(query.exec());
    query.finish();

    QThreadPool workers;
    workers.setMaxThreadCount(1);
    QSemaphore start;
    auto* mainThread = QThread::currentThread();
    auto future = QtConcurrent::run(&workers, [&] {
        start.acquire();
        bool saved = false;
        {
            const mixxx::DbConnectionPooler connection(pool);
            if (connection.isPooling() && QThread::currentThread() != mainThread) {
                const QSqlDatabase workerDb = mixxx::DbConnectionPooled(pool);
                const auto first = saveInlineComment(workerDb, 1, QStringLiteral("FAST"),
                        QStringLiteral("SLOW INTRO"), folder.path(), true);
                const auto stale = saveInlineComment(workerDb, 1, QStringLiteral("FAST"),
                        QStringLiteral("Z7"), folder.path(), true);
                const auto second = saveInlineComment(workerDb, 1, QStringLiteral("SLOW INTRO"),
                        QStringLiteral("Z7"), folder.path(), true);
                saved = !first.isEmpty() && stale.isEmpty() && !second.isEmpty();
            }
        }
        return saved;
    });
    QEventLoop loop;
    QFutureWatcher<bool> watcher;
    QObject::connect(&watcher, &QFutureWatcher<bool>::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(future);
    bool eventProcessed = false;
    QTimer::singleShot(0, &loop, [&] {
        eventProcessed = true;
        start.release();
    });
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(15000);
    loop.exec();
    start.release();
    workers.waitForDone();
    EXPECT_TRUE(eventProcessed);
    ASSERT_TRUE(future.result());
    ASSERT_TRUE(query.exec(QStringLiteral("SELECT comment FROM rekordbox_library WHERE id = 1")));
    ASSERT_TRUE(query.next());
    EXPECT_EQ(query.value(0).toString(), QStringLiteral("Z7"));
}

TEST(RekordboxComments, InlineCopiesAreCumulative) {
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    QFile original(folder.filePath(QStringLiteral("export.pdb")));
    const auto bytes = exampleDatabase();
    ASSERT_TRUE(original.open(QIODevice::WriteOnly));
    ASSERT_EQ(original.write(bytes), bytes.size());
    original.close();
    const auto connection = QStringLiteral("rekordbox-inline-test");
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TABLE rekordbox_library "
                "(id INTEGER PRIMARY KEY, rb_id INTEGER, title TEXT, comment TEXT, pdb_path TEXT)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library VALUES "
                "(1,10,'Demo','FAST',?), (2,11,'Demo','FAST',?)"));
        query.addBindValue(original.fileName());
        query.addBindValue(original.fileName());
        ASSERT_TRUE(query.exec());
        const auto old = QStringLiteral("FAST");
        const auto first = QStringLiteral("SLOW INTRO");
        const auto second = QStringLiteral("Z7");
        EXPECT_TRUE(saveInlineComment(db, 1, old, first, folder.path(), false).isEmpty());
        ASSERT_FALSE(saveInlineComment(db, 1, old, first, folder.path(), true).isEmpty());
        EXPECT_TRUE(saveInlineComment(db, 1, old, second, folder.path(), true).isEmpty());
        QFile copy(saveInlineComment(db, 2, old, second, folder.path(), true));
        ASSERT_TRUE(copy.open(QIODevice::ReadOnly));
        const auto rows = readComments(copy.readAll());
        EXPECT_EQ(rows.value(10).comment, first);
        EXPECT_EQ(rows.value(11).comment, second);
        ASSERT_TRUE(original.open(QIODevice::ReadOnly));
        EXPECT_EQ(original.readAll(), bytes);
    }
    QSqlDatabase::removeDatabase(connection);
}

TEST(RekordboxComments, WriteBackAndRecover) {
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const auto path = folder.filePath(QStringLiteral("export.pdb"));
    const auto backups = folder.filePath(QStringLiteral("backups"));
    const auto bytes = exampleDatabase();
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(bytes), bytes.size());
    file.close();
    const auto read = [](const QString& name) {
        QFile input(name);
        return input.open(QIODevice::ReadOnly) ? input.readAll() : QByteArray{};
    };
    const auto connection = QStringLiteral("usb-test");
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        ASSERT_TRUE(db.open());
        QSqlQuery query(db);
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TABLE rekordbox_library "
                "(id INTEGER PRIMARY KEY, rb_id INTEGER, title TEXT, comment TEXT, pdb_path TEXT, rating INTEGER DEFAULT 0)")));
        query.prepare(QStringLiteral("INSERT INTO rekordbox_library (id,rb_id,title,comment,pdb_path) VALUES (1,10,'Demo','FAST',?)"));
        query.addBindValue(path);
        ASSERT_TRUE(query.exec());
        QString error;
        bool present = false;
        WriteTarget target{path, [&present] { return present; }};
        const auto save = [&] {
            return saveInlineComment(db, 1, QStringLiteral("FAST"), QStringLiteral("FAST INTRO"),
                    backups, true, target, &error);
        };
        const WriteTarget automatic{{}, {}, {}, true};
        EXPECT_TRUE(saveInlineComment(db, 1, QStringLiteral("FAST"), QStringLiteral("FAST INTRO"),
                            backups, true, automatic, &error)
                            .isEmpty());
        EXPECT_FALSE(error.isEmpty());
        EXPECT_EQ(read(path), bytes);
        EXPECT_TRUE(save().isEmpty());
        EXPECT_EQ(read(path), bytes);
        present = true;
        target.readyToWrite = [] { return false; };
        EXPECT_TRUE(save().isEmpty());
        EXPECT_FALSE(error.isEmpty());
        EXPECT_EQ(read(path), bytes);
        int checks = 0;
        target.readyToWrite = [&checks] { return ++checks == 1; };
        EXPECT_TRUE(save().isEmpty());
        EXPECT_FALSE(error.isEmpty());
        EXPECT_EQ(read(path), bytes);
        target.readyToWrite = {};
        ASSERT_TRUE(query.exec(QStringLiteral("CREATE TRIGGER fail BEFORE UPDATE ON rekordbox_library "
                "BEGIN SELECT RAISE(ABORT,'test failure'); END")));
        EXPECT_TRUE(save().isEmpty());
        EXPECT_FALSE(error.isEmpty());
        EXPECT_EQ(read(path), bytes);
        ASSERT_TRUE(query.exec(QStringLiteral("DROP TRIGGER fail")));
        const auto result = save(); EXPECT_EQ(result, path) << error.toStdString();
        EXPECT_EQ(readComments(read(path)).value(10).comment, QStringLiteral("FAST INTRO"));
        EXPECT_TRUE(save().isEmpty());
        const auto next = saveInlineComment(db, 1, QStringLiteral("FAST INTRO"),
                QStringLiteral("OUTRO"), backups, true, target, &error);
        ASSERT_EQ(next, path) << error.toStdString();
        EXPECT_EQ(readComments(read(path)).value(10).comment, QStringLiteral("OUTRO"));
        EXPECT_EQ(readComments(read(path)).value(11).comment, QStringLiteral("FAST"));
        EXPECT_TRUE(QDir(backups).entryList(QDir::Files).isEmpty());
        const auto expectedRating = editRating(read(path), 10, 0, 4, true);
        ASSERT_FALSE(expectedRating.isEmpty());
        ASSERT_EQ(saveInlineRating(db, 1, 0, 4, backups, true, target, &error), path)
                << error.toStdString();
        EXPECT_EQ(read(path), expectedRating);
        EXPECT_TRUE(saveInlineRating(db, 1, 0, 5, backups, true, target, &error).isEmpty());
    }
    QSqlDatabase::removeDatabase(connection);
}
}
