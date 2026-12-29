#include "library/rekordbox/onelibrary.h"
#include "library/rekordbox/onelibrarycodec.h"
#include "library/rekordbox/timing.h"

#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryFile>
#include <QUuid>
#include <algorithm>
#include <functional>
#include <limits>

namespace mixxx::rekordbox {
namespace {
bool withDatabase(const QByteArray& plain, bool writable,
        const std::function<bool(QSqlDatabase&)>& operation, QByteArray* updated = nullptr) {
    const ScopedTiming timing(writable ? "sqlite mutate and validate" : "sqlite read and validate");
    if (plain.isEmpty()) {
        return false;
    }
    QTemporaryFile file;
    if (!file.open() || file.write(plain) != plain.size() || !file.flush()) {
        return false;
    }
    const auto path = file.fileName();
    file.close();
    const auto connection = QUuid::createUuid().toString();
    bool ok = false;
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        if (db.open()) {
            QSqlQuery settings(db);
            ok = settings.exec(QStringLiteral("PRAGMA trusted_schema=OFF")) &&
                    settings.exec(QStringLiteral("PRAGMA journal_mode=DELETE")) &&
                    settings.exec(QStringLiteral("PRAGMA foreign_keys=ON")) &&
                    operation(db);
            settings.finish();
            if (ok && writable) {
                ok = settings.exec(QStringLiteral("PRAGMA integrity_check")) &&
                        settings.next() && settings.value(0).toString() == QStringLiteral("ok");
                settings.finish();
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(connection);
    if (ok && writable && updated) {
        QFile result(path);
        ok = result.open(QIODevice::ReadOnly);
        if (ok) {
            *updated = result.readAll();
        }
    }
    return ok;
}

QString searchText(const QString& text) {
    return text.normalized(QString::NormalizationForm_KC).toUpper();
}

bool validPlaylistName(const QString& name) {
    return !name.isEmpty() && name == name.trimmed() && !name.contains(QChar::Null) &&
            !name.contains(QChar('\n')) && !name.contains(QChar('\r')) &&
            !name.contains(QChar(0x0085)) && !name.contains(QChar(0x2028)) &&
            !name.contains(QChar(0x2029)) && !name.contains(QStringLiteral("-->"));
}

bool uniquePlaylistName(QSqlDatabase& db, quint32 parent, const QString& name, quint32 excludedId) {
    QSqlQuery query(db);
    query.prepare(QStringLiteral(
            "SELECT name FROM playlist WHERE coalesce(playlist_id_parent,0)=? "
            "AND (?=0 OR playlist_id<>?)"));
    query.addBindValue(parent);
    query.addBindValue(excludedId);
    query.addBindValue(excludedId);
    if (!query.exec()) {
        return false;
    }
    const auto normalizedName = name.normalized(QString::NormalizationForm_C);
    while (query.next()) {
        const auto sibling = query.value(0).toString().trimmed().normalized(QString::NormalizationForm_C);
        if (QString::compare(sibling, normalizedName, Qt::CaseInsensitive) == 0) {
            return false;
        }
    }
    return !query.lastError().isValid();
}

QByteArray mutatePlaylists(const QByteArray& encrypted,
        const std::function<bool(QSqlDatabase&)>& operation) {
    const ScopedTiming timing("playlist mutation");
    QByteArray updated;
    const bool success = withDatabase(decryptOneLibrary(encrypted), true, [&](QSqlDatabase& db) {
        if (!db.transaction()) {
            return false;
        }
        if (!operation(db) || !db.commit()) {
            db.rollback();
            return false;
        }
        return true;
    }, &updated);
    if (!success) {
        return {};
    }
    const auto result = encryptOneLibrary(updated, encrypted);
    return !result.isEmpty() && decryptOneLibrary(result) == updated ? result : QByteArray{};
}

bool hasSupportedPlaylistContentSchema(QSqlDatabase& db) {
    QSqlQuery query(db);
    if (!query.exec(QStringLiteral("PRAGMA table_xinfo(playlist_content)"))) {
        return false;
    }
    QSet<QString> columns;
    while (query.next()) {
        if (query.value(6).toInt() != 0) {
            return false;
        }
        columns.insert(query.value(1).toString().toLower());
    }
    const QSet<QString> expected{QStringLiteral("playlist_id"), QStringLiteral("content_id"),
            QStringLiteral("sequenceno")};
    return !query.lastError().isValid() && columns == expected;
}

bool matchesPlaylistTracks(QSqlDatabase& db, quint32 id, const QMap<int, quint32>& previous) {
    if (!hasSupportedPlaylistContentSchema(db)) {
        return false;
    }
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT 1 FROM playlist WHERE playlist_id=? AND attribute=0"));
    query.addBindValue(id);
    if (!query.exec() || !query.next()) {
        return false;
    }
    query.finish();
    query.prepare(QStringLiteral(
            "SELECT sequenceNo,content_id,typeof(sequenceNo),typeof(content_id) "
            "FROM playlist_content WHERE playlist_id=?"));
    query.addBindValue(id);
    if (!query.exec()) {
        return false;
    }
    QMap<int, quint32> current;
    while (query.next()) {
        bool sequenceOk = false;
        bool contentOk = false;
        const auto sequence = query.value(0).toLongLong(&sequenceOk);
        const auto content = query.value(1).toLongLong(&contentOk);
        if (query.value(2).toString() != QStringLiteral("integer") ||
                query.value(3).toString() != QStringLiteral("integer") ||
                !sequenceOk || sequence < 0 || sequence > std::numeric_limits<int>::max() ||
                !contentOk || content <= 0 || content > std::numeric_limits<quint32>::max() ||
                current.contains(static_cast<int>(sequence))) {
            return false;
        }
        current.insert(static_cast<int>(sequence), static_cast<quint32>(content));
    }
    return !query.lastError().isValid() && current == previous;
}
}

OneLibraryContents readOneLibrary(const QByteArray& encrypted) {
    OneLibraryContents result;
    const auto plain = decryptOneLibrary(encrypted);
    result.valid = withDatabase(plain, false, [&](QSqlDatabase& db) {
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral(
                    "SELECT c.content_id,c.title,coalesce(a.name,''),coalesce(b.name,''),"
                    "coalesce(g.name,''),coalesce(c.djComment,''),c.path,c.analysisDataFilePath,"
                    "coalesce(k.name,''),c.rating,c.releaseYear,c.trackNo,c.bpmx100,c.bitrate,c.length "
                    "FROM content c LEFT JOIN artist a ON a.artist_id=c.artist_id_artist "
                    "LEFT JOIN album b ON b.album_id=c.album_id "
                    "LEFT JOIN genre g ON g.genre_id=c.genre_id "
                    "LEFT JOIN key k ON k.key_id=c.key_id ORDER BY c.content_id"))) {
            return false;
        }
        while (query.next()) {
            result.tracks.push_back({query.value(0).toUInt(), query.value(1).toString(),
                    query.value(2).toString(), query.value(3).toString(), query.value(4).toString(),
                    query.value(5).toString(), query.value(6).toString(), query.value(7).toString(),
                    query.value(8).toString(), query.value(9).toInt(), query.value(10).toInt(),
                    query.value(11).toInt(), query.value(12).toInt(), query.value(13).toInt(),
                    query.value(14).toInt()});
        }
        query.finish();
        if (!query.exec(QStringLiteral(
                    "SELECT playlist_id,playlist_id_parent,sequenceNo,name,attribute FROM playlist "
                    "ORDER BY sequenceNo"))) {
            return false;
        }
        QMap<quint32, qsizetype> indexes;
        while (query.next()) {
            const auto id = query.value(0).toUInt();
            indexes.insert(id, result.playlists.size());
            result.playlists.push_back({id, query.value(1).toUInt(), query.value(2).toInt(),
                    query.value(3).toString(), query.value(4).toInt() == 1, {}});
        }
        query.finish();
        if (!query.exec(QStringLiteral(
                    "SELECT playlist_id,content_id,sequenceNo FROM playlist_content ORDER BY sequenceNo"))) {
            return false;
        }
        while (query.next()) {
            const auto it = indexes.constFind(query.value(0).toUInt());
            if (it == indexes.cend()) {
                return false;
            }
            result.playlists[*it].tracks.insert(query.value(2).toInt(), query.value(1).toUInt());
        }
        return !query.lastError().isValid();
    });
    if (!result.valid) {
        return {};
    }
    return result;
}

QByteArray editOneLibrary(const QByteArray& encrypted, quint32 id,
        const QString& field, const QVariant& previous, const QVariant& value,
        const QString& previousPath, const QString& newPath) {
    const ScopedTiming timing("metadata mutation");
    const bool artist = field == QStringLiteral("artist");
    const bool album = field == QStringLiteral("album");
    const bool genre = field == QStringLiteral("genre");
    const bool title = field == QStringLiteral("title");
    const bool comment = field == QStringLiteral("comment");
    const bool rating = field == QStringLiteral("rating");
    const bool year = field == QStringLiteral("year");
    const bool number = field == QStringLiteral("tracknumber");
    if ((previousPath.isEmpty() != newPath.isEmpty()) ||
            (!newPath.isEmpty() && ((!artist && !album) || previousPath == newPath ||
                    previousPath.contains(QChar::Null) || newPath.contains(QChar::Null))) ||
            (!artist && !album && !genre && !title && !comment && !rating && !year && !number) ||
            previous == value || ((artist || album || genre || title) && value.toString().trimmed().isEmpty()) ||
            value.toString().contains(QChar::Null)) {
        return {};
    }
    if (rating || year || number) {
        bool ok = false;
        const int n = value.toString().toInt(&ok);
        if (!ok || n < 0 || (rating && n > 5) || (year && n > 9999)) {
            return {};
        }
    }
    const auto plain = decryptOneLibrary(encrypted);
    QByteArray updated;
    const bool success = withDatabase(plain, true, [&](QSqlDatabase& db) {
        const QString table = artist ? QStringLiteral("artist") : album ? QStringLiteral("album") : QStringLiteral("genre");
        const QString reference = artist ? QStringLiteral("artist_id_artist") : album ? QStringLiteral("album_id") : QStringLiteral("genre_id");
        const QString column = title ? QStringLiteral("title") : comment ? QStringLiteral("djComment")
                : rating ? QStringLiteral("rating") : year ? QStringLiteral("releaseYear") : QStringLiteral("trackNo");
        QSqlQuery query(db);
        if (!db.transaction()) {
            return false;
        }
        const auto fail = [&] { db.rollback(); return false; };
        const QString select = artist || album || genre
                ? QStringLiteral("SELECT coalesce(r.name,'') FROM content c LEFT JOIN %1 r ON r.%1_id=c.%2 WHERE c.content_id=?").arg(table, reference)
                : rating || year || number
                ? QStringLiteral("SELECT coalesce(%1,0) FROM content WHERE content_id=?").arg(column)
                : QStringLiteral("SELECT coalesce(%1,'') FROM content WHERE content_id=?").arg(column);
        query.prepare(select);
        query.addBindValue(id);
        if (!query.exec() || !query.next() || query.value(0).toString() != previous.toString()) {
            query.finish();
            return fail();
        }
        query.finish();
        if (artist || album || genre) {
            query.prepare(QStringLiteral("SELECT %1_id FROM %1 WHERE name=?").arg(table));
            query.addBindValue(value.toString());
            if (!query.exec()) {
                return fail();
            }
            QVariant refId;
            if (query.next()) {
                refId = query.value(0);
                if (query.next()) {
                    query.finish();
                    return fail();
                }
            }
            query.finish();
            if (!refId.isValid()) {
                const auto insert = genre ? QStringLiteral("INSERT INTO genre(name) VALUES(?)")
                        : QStringLiteral("INSERT INTO %1(name,nameForSearch) VALUES(?,?)").arg(table);
                query.prepare(insert);
                query.addBindValue(value.toString());
                if (!genre) {
                    query.addBindValue(searchText(value.toString()));
                }
                if (!query.exec()) {
                    return fail();
                }
                refId = query.lastInsertId();
                query.finish();
                if (!refId.isValid()) {
                    return fail();
                }
            }
            query.prepare(QStringLiteral("UPDATE content SET %1=? WHERE content_id=?").arg(reference));
            query.addBindValue(refId);
        } else {
            query.prepare(title ? QStringLiteral("UPDATE content SET title=?,titleForSearch=? WHERE content_id=?")
                                : QStringLiteral("UPDATE content SET %1=? WHERE content_id=?").arg(column));
            query.addBindValue(value);
            if (title) {
                query.addBindValue(searchText(value.toString()));
            }
        }
        query.addBindValue(id);
        if (!query.exec() || query.numRowsAffected() != 1) {
            query.finish();
            return fail();
        }
        query.finish();
        if (!newPath.isEmpty()) {
            query.prepare(QStringLiteral("UPDATE content SET path=? WHERE content_id=? AND path=?"));
            query.addBindValue(newPath);
            query.addBindValue(id);
            query.addBindValue(previousPath);
            if (!query.exec() || query.numRowsAffected() != 1) {
                query.finish();
                return fail();
            }
            query.finish();
        }
        return db.commit();
    }, &updated);
    if (!success) {
        return {};
    }
    const auto result = encryptOneLibrary(updated, encrypted);
    return !result.isEmpty() && decryptOneLibrary(result) == updated ? result : QByteArray{};
}

QByteArray renameOneLibraryPlaylist(const QByteArray& encrypted, quint32 id,
        const QString& previous, const QString& name) {
    if (!validPlaylistName(name) || name == previous) {
        return {};
    }
    return mutatePlaylists(encrypted, [&](QSqlDatabase& db) {
        QSqlQuery query(db);
        query.prepare(QStringLiteral(
                "SELECT name,coalesce(playlist_id_parent,0) FROM playlist WHERE playlist_id=? AND attribute=0"));
        query.addBindValue(id);
        if (!query.exec() || !query.next() || query.value(0).toString() != previous) {
            return false;
        }
        const auto parent = query.value(1).toUInt();
        query.finish();
        if (!uniquePlaylistName(db, parent, name, id)) {
            return false;
        }
        query.prepare(QStringLiteral("UPDATE playlist SET name=? WHERE playlist_id=?"));
        query.addBindValue(name);
        query.addBindValue(id);
        const bool ok = query.exec() && query.numRowsAffected() == 1;
        query.finish();
        return ok;
    });
}

QByteArray createOneLibraryPlaylist(const QByteArray& encrypted, quint32 parent,
        const QString& name) {
    if (!validPlaylistName(name)) {
        return {};
    }
    return mutatePlaylists(encrypted, [&](QSqlDatabase& db) {
        QSqlQuery query(db);
        if (parent != 0) {
            query.prepare(QStringLiteral("SELECT 1 FROM playlist WHERE playlist_id=? AND attribute=1"));
            query.addBindValue(parent);
            if (!query.exec() || !query.next()) {
                return false;
            }
            query.finish();
        }
        if (!uniquePlaylistName(db, parent, name, 0)) {
            return false;
        }
        if (!query.exec(QStringLiteral("SELECT coalesce(max(playlist_id),0) FROM playlist")) || !query.next()) {
            return false;
        }
        bool idOk = false;
        const auto maxId = query.value(0).toLongLong(&idOk);
        query.finish();
        if (!idOk || maxId < 0 || maxId >= std::numeric_limits<quint32>::max()) {
            return false;
        }
        query.prepare(QStringLiteral(
                "SELECT coalesce(max(sequenceNo),-1) FROM playlist WHERE coalesce(playlist_id_parent,0)=?"));
        query.addBindValue(parent);
        if (!query.exec() || !query.next()) {
            return false;
        }
        bool sequenceOk = false;
        const auto maxSequence = query.value(0).toLongLong(&sequenceOk);
        query.finish();
        if (!sequenceOk || maxSequence < -1 || maxSequence >= std::numeric_limits<int>::max()) {
            return false;
        }
        query.prepare(QStringLiteral(
                "INSERT INTO playlist(playlist_id,playlist_id_parent,sequenceNo,name,attribute) VALUES(?,?,?,?,0)"));
        query.addBindValue(maxId + 1);
        query.addBindValue(parent);
        query.addBindValue(maxSequence + 1);
        query.addBindValue(name);
        const bool ok = query.exec() && query.numRowsAffected() == 1;
        query.finish();
        return ok;
    });
}

QByteArray setOneLibraryPlaylistTracks(const QByteArray& encrypted, quint32 id,
        const QMap<int, quint32>& previous, const QVector<quint32>& orderedIds) {
    if (orderedIds.size() > std::numeric_limits<int>::max()) {
        return {};
    }
    return mutatePlaylists(encrypted, [&](QSqlDatabase& db) {
        if (!matchesPlaylistTracks(db, id, previous) || previous.values() == orderedIds) {
            return false;
        }
        QSqlQuery query(db);
        QSet<quint32> trackIds;
        for (const auto trackId : orderedIds) {
            trackIds.insert(trackId);
        }
        query.prepare(QStringLiteral("SELECT 1 FROM content WHERE content_id=?"));
        for (const auto trackId : trackIds) {
            if (trackId == 0) {
                return false;
            }
            query.bindValue(0, trackId);
            if (!query.exec() || !query.next()) {
                return false;
            }
            query.finish();
        }
        query.prepare(QStringLiteral("DELETE FROM playlist_content WHERE playlist_id=?"));
        query.addBindValue(id);
        if (!query.exec() || query.numRowsAffected() != previous.size()) {
            return false;
        }
        query.finish();
        query.prepare(QStringLiteral(
                "INSERT INTO playlist_content(playlist_id,content_id,sequenceNo) VALUES(?,?,?)"));
        for (qsizetype i = 0; i < orderedIds.size(); ++i) {
            query.bindValue(0, id);
            query.bindValue(1, orderedIds[i]);
            query.bindValue(2, static_cast<int>(i + 1));
            if (!query.exec() || query.numRowsAffected() != 1) {
                return false;
            }
            query.finish();
        }
        return true;
    });
}

QByteArray moveOneLibraryPlaylist(const QByteArray& encrypted, const OneLibraryPlaylist& previous,
        quint32 parent, int row) {
    if (!previous.id || previous.folder || previous.sequence < 0 || row < -1) {
        return {};
    }
    return mutatePlaylists(encrypted, [&](QSqlDatabase& db) {
        if (!matchesPlaylistTracks(db, previous.id, previous.tracks)) {
            return false;
        }
        QSqlQuery query(db);
        query.prepare(QStringLiteral(
                "SELECT coalesce(playlist_id_parent,0),sequenceNo,name,typeof(sequenceNo), "
                "typeof(coalesce(playlist_id_parent,0)) FROM playlist WHERE playlist_id=? AND attribute=0"));
        query.addBindValue(previous.id);
        if (!query.exec() || !query.next() ||
                query.value(0).toULongLong() != previous.parent ||
                query.value(1).toLongLong() != previous.sequence ||
                query.value(2).toString() != previous.name ||
                query.value(3).toString() != QStringLiteral("integer") ||
                query.value(4).toString() != QStringLiteral("integer")) {
            return false;
        }
        query.finish();
        query.prepare(QStringLiteral("SELECT 1 FROM playlist WHERE playlist_id_parent=? LIMIT 1"));
        query.addBindValue(previous.id);
        if (!query.exec() || query.next() || query.lastError().isValid()) {
            return false;
        }
        query.finish();
        for (const auto folder : {previous.parent, parent}) {
            if (!folder) {
                continue;
            }
            query.prepare(QStringLiteral("SELECT 1 FROM playlist WHERE playlist_id=? AND attribute=1"));
            query.addBindValue(folder);
            if (!query.exec() || !query.next()) {
                return false;
            }
            query.finish();
        }
        if (!uniquePlaylistName(db, parent, previous.name, previous.id)) {
            return false;
        }
        const auto siblings = [&](quint32 folder, QMap<int, quint32>* result) {
            query.prepare(QStringLiteral(
                    "SELECT playlist_id,sequenceNo,typeof(sequenceNo),attribute FROM playlist "
                    "WHERE coalesce(playlist_id_parent,0)=? ORDER BY sequenceNo"));
            query.addBindValue(folder);
            if (!query.exec()) {
                return false;
            }
            QSet<quint32> ids;
            while (query.next()) {
                bool idOk = false;
                bool sequenceOk = false;
                const auto id = query.value(0).toLongLong(&idOk);
                const auto sequence = query.value(1).toLongLong(&sequenceOk);
                const auto attribute = query.value(3).toString();
                if (!idOk || id <= 0 || id > std::numeric_limits<quint32>::max() ||
                        !sequenceOk || sequence < 0 || sequence > std::numeric_limits<int>::max() ||
                        query.value(2).toString() != QStringLiteral("integer") ||
                        (attribute != QStringLiteral("0") && attribute != QStringLiteral("1")) ||
                        result->contains(int(sequence)) || ids.contains(quint32(id))) {
                    return false;
                }
                result->insert(int(sequence), quint32(id));
                ids.insert(quint32(id));
            }
            const bool ok = !query.lastError().isValid();
            query.finish();
            return ok;
        };
        QMap<int, quint32> source;
        QMap<int, quint32> destination;
        if (!siblings(previous.parent, &source) || source.value(previous.sequence) != previous.id) {
            return false;
        }
        if (parent == previous.parent) {
            destination = source;
        } else if (!siblings(parent, &destination)) {
            return false;
        }
        if (row == -1) {
            row = destination.size();
        }
        if (row > destination.size()) {
            return false;
        }
        const int oldRow = source.keys().indexOf(previous.sequence);
        if (parent == previous.parent && (row == oldRow || row == oldRow + 1)) {
            return false;
        }
        auto sourceIds = source.values();
        auto destinationIds = destination.values();
        sourceIds.removeAt(oldRow);
        if (parent == previous.parent) {
            destinationIds = sourceIds;
            if (row > oldRow) {
                --row;
            }
        }
        destinationIds.insert(row, previous.id);
        auto sourceSlots = source.keys();
        auto destinationSlots = destination.keys();
        if (parent != previous.parent) {
            sourceSlots.removeLast();
            if (!destinationSlots.isEmpty() && destinationSlots.last() == std::numeric_limits<int>::max()) {
                return false;
            }
            destinationSlots.push_back(destinationSlots.isEmpty() ? 0 : destinationSlots.last() + 1);
        }
        const qint64 count = parent == previous.parent ? source.size() : source.size() + destination.size();
        const qint64 temporaryStart = std::max<qint64>(
                source.lastKey(), destinationSlots.isEmpty() ? 0 : destinationSlots.last()) + 1;
        if (temporaryStart + count > std::numeric_limits<int>::max()) {
            return false;
        }
        int temporary = int(temporaryStart);
        const auto stage = [&](const QMap<int, quint32>& group, quint32 folder) {
            for (auto it = group.cbegin(); it != group.cend(); ++it) {
                query.prepare(QStringLiteral(
                        "UPDATE playlist SET sequenceNo=? WHERE playlist_id=? "
                        "AND coalesce(playlist_id_parent,0)=? AND sequenceNo=?"));
                query.addBindValue(temporary++);
                query.addBindValue(it.value());
                query.addBindValue(folder);
                query.addBindValue(it.key());
                if (!query.exec() || query.numRowsAffected() != 1) {
                    return false;
                }
                query.finish();
            }
            return true;
        };
        if (!stage(source, previous.parent) ||
                (parent != previous.parent && !stage(destination, parent))) {
            return false;
        }
        const auto assign = [&](const auto& ids, const auto& positions) {
            for (qsizetype i = 0; i < ids.size(); ++i) {
                if (parent != previous.parent && ids[i] == previous.id) {
                    query.prepare(QStringLiteral(
                            "UPDATE playlist SET playlist_id_parent=?,sequenceNo=? WHERE playlist_id=?"));
                    query.addBindValue(parent);
                    query.addBindValue(positions[i]);
                    query.addBindValue(ids[i]);
                } else {
                    query.prepare(QStringLiteral("UPDATE playlist SET sequenceNo=? WHERE playlist_id=?"));
                    query.addBindValue(positions[i]);
                    query.addBindValue(ids[i]);
                }
                if (!query.exec() || query.numRowsAffected() != 1) {
                    return false;
                }
                query.finish();
            }
            return true;
        };
        return (parent == previous.parent || assign(sourceIds, sourceSlots)) &&
                assign(destinationIds, destinationSlots);
    });
}

QByteArray removeOneLibraryPlaylist(const QByteArray& encrypted, const OneLibraryPlaylist& previous) {
    if (previous.id == 0 || previous.folder || previous.sequence < 0) {
        return {};
    }
    return mutatePlaylists(encrypted, [&](QSqlDatabase& db) {
        if (!matchesPlaylistTracks(db, previous.id, previous.tracks)) {
            return false;
        }
        QSqlQuery query(db);
        query.prepare(QStringLiteral(
                "SELECT coalesce(playlist_id_parent,0),sequenceNo,name FROM playlist WHERE playlist_id=?"));
        query.addBindValue(previous.id);
        if (!query.exec() || !query.next()) {
            return false;
        }
        bool parentOk = false;
        const auto parent = query.value(0).toLongLong(&parentOk);
        if (!parentOk || parent != previous.parent || query.value(1).toLongLong() != previous.sequence ||
                query.value(2).toString() != previous.name) {
            return false;
        }
        query.finish();
        query.prepare(QStringLiteral("SELECT 1 FROM playlist WHERE playlist_id_parent=? LIMIT 1"));
        query.addBindValue(previous.id);
        if (!query.exec() || query.next() || query.lastError().isValid()) {
            return false;
        }
        query.finish();
        query.prepare(QStringLiteral(
                "SELECT playlist_id,sequenceNo,typeof(sequenceNo) FROM playlist "
                "WHERE coalesce(playlist_id_parent,0)=? ORDER BY sequenceNo"));
        query.addBindValue(previous.parent);
        if (!query.exec()) {
            return false;
        }
        QMap<int, quint32> siblings;
        while (query.next()) {
            bool idOk = false;
            bool sequenceOk = false;
            const auto siblingId = query.value(0).toLongLong(&idOk);
            const auto sequence = query.value(1).toLongLong(&sequenceOk);
            if (!idOk || siblingId <= 0 || siblingId > std::numeric_limits<quint32>::max() ||
                    !sequenceOk || query.value(2).toString() != QStringLiteral("integer") ||
                    sequence < 0 || sequence > std::numeric_limits<int>::max() ||
                    siblings.contains(static_cast<int>(sequence))) {
                return false;
            }
            siblings.insert(static_cast<int>(sequence), static_cast<quint32>(siblingId));
        }
        if (query.lastError().isValid() || siblings.value(previous.sequence, 0) != previous.id) {
            return false;
        }
        query.finish();
        query.prepare(QStringLiteral("DELETE FROM playlist_content WHERE playlist_id=?"));
        query.addBindValue(previous.id);
        if (!query.exec() || query.numRowsAffected() != previous.tracks.size()) {
            return false;
        }
        query.finish();
        query.prepare(QStringLiteral("DELETE FROM playlist WHERE playlist_id=? AND attribute=0"));
        query.addBindValue(previous.id);
        if (!query.exec() || query.numRowsAffected() != 1) {
            return false;
        }
        query.finish();
        query.prepare(QStringLiteral("UPDATE playlist SET sequenceNo=? WHERE playlist_id=? AND sequenceNo=?"));
        const auto& orderedSiblings = siblings;
        for (auto it = orderedSiblings.upperBound(previous.sequence); it != orderedSiblings.cend(); ++it) {
            query.bindValue(0, it.key() - 1);
            query.bindValue(1, it.value());
            query.bindValue(2, it.key());
            if (!query.exec() || query.numRowsAffected() != 1) {
                return false;
            }
            query.finish();
        }
        return true;
    });
}
}
