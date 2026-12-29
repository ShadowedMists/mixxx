#include "library/rekordbox/commentlab.h"
#include "library/rekordbox/onelibrary.h"

#include "library/rekordbox/exportpaths.h"
#include "library/rekordbox/mediapath.h"
#include "library/rekordbox/timing.h"

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <mutex>
#include <QSaveFile>
#include <QLockFile>
#include <QFileInfo>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <tlhelp32.h>
#endif
#include <QLineEdit>
#include <QDir>
#include <QFile>
#include <QInputDialog>
#include <QMessageBox>
#include <QStandardPaths>
#include <QTemporaryFile>

#include <QSet>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QtEndian>
#include <rekordbox_pdb.h>

namespace mixxx::rekordbox {
namespace {
using Pdb = rekordbox_pdb_t;

QString decode(Pdb::device_sql_string_t* field) {
    if (auto* s = dynamic_cast<Pdb::device_sql_short_ascii_t*>(field->body())) {
        return QString::fromStdString(s->text());
    }
    if (auto* s = dynamic_cast<Pdb::device_sql_long_ascii_t*>(field->body())) {
        return QString::fromStdString(s->text());
    }
    auto raw = static_cast<Pdb::device_sql_long_utf16le_t*>(field->body())->text();
    QString result;
    for (size_t i = 0; i + 1 < raw.size(); i += 2) {
        result += QChar(qFromLittleEndian<quint16>(raw.data() + i));
    }
    return result;
}

struct CommentLayout {
    qsizetype row = 0;
    qsizetype end = 0;
    qsizetype capacity = 0;
};

CommentLayout layoutFor(const QByteArray& bytes, const CommentRow& item, quint32 id) {
    const auto page = item.offset / 4096 * 4096;
    const auto word = [&](qsizetype pos) {
        return qFromLittleEndian<quint16>(bytes.constData() + pos);
    };
    const int count = word(page + 24) & 8191;
    const auto heap = page + 40;
    const auto limit = heap + word(page + 30);
    if (count < 1 || count > 16 || limit > page + 4060) {
        return {};
    }
    qsizetype row = 0;
    qsizetype boundary = limit;
    const auto mask = word(page + 4092);
    for (int i = count - 1; i >= 0; --i) {
        const auto start = heap + word(page + 4090 - 2 * i);
        if (start + 136 > boundary) {
            return {};
        }
        if (item.offset >= start && item.offset < boundary) {
            if (!(mask & (1 << i)) ||
                    qFromLittleEndian<quint32>(bytes.constData() + start + 72) != id) {
                return {};
            }
            row = start;
            break;
        }
        boundary = start;
    }
    if (!row || row + word(row + 126) + 1 != item.offset) {
        return {};
    }
    auto end = item.offset + item.comment.size();
    for (int i = 17; i <= 20; ++i) {
        if (end >= boundary || row + word(row + 94 + i * 2) != end) {
            return {};
        }
        const auto tag = quint8(bytes.at(end));
        if (!(tag & 1) || tag < 3) {
            return {};
        }
        end += tag >> 1;
    }
    if (end > boundary || !std::all_of(bytes.cbegin() + end,
                                  bytes.cbegin() + boundary,
                                  [](char c) { return c == 0; })) {
        return {};
    }
    return {row, end, std::min<qsizetype>(126, item.comment.size() + boundary - end)};
}

bool printable(const QString& text) {
    return std::all_of(text.begin(), text.end(), [](QChar c) {
        return c.unicode() >= 32 && c.unicode() <= 126;
    });
}

qsizetype stringSizeAt(const QByteArray& data, qsizetype pos, qsizetype limit) {
    if (pos < 0 || pos >= limit || limit > data.size()) {
        return 0;
    }
    const auto tag = quint8(data.at(pos));
    if (tag & 1) {
        const qsizetype size = tag >> 1;
        return size >= 1 && size <= limit - pos ? size : 0;
    }
    if ((tag != 0x40 && tag != 0x90) || limit - pos < 4) {
        return 0;
    }
    const qsizetype size = qFromLittleEndian<quint16>(data.constData() + pos + 1);
    return size >= 4 && size <= limit - pos && (tag != 0x90 || size % 2 == 0) ? size : 0;
}

QByteArray encodeString(const QString& text) {
    if (!text.isValidUtf16() || text.contains(QChar::Null) || text.size() > 1000) {
        return {};
    }
    if (printable(text) && text.size() <= 126) {
        QByteArray bytes(1, char(2 * (text.size() + 1) + 1));
        return bytes + text.toLatin1();
    }
    QByteArray bytes(4 + text.size() * 2, 0);
    bytes[0] = char(0x90);
    qToLittleEndian<quint16>(quint16(bytes.size()), bytes.data() + 1);
    for (qsizetype i = 0; i < text.size(); ++i) {
        qToLittleEndian<quint16>(text.at(i).unicode(), bytes.data() + 4 + 2 * i);
    }
    return bytes;
}

qsizetype rowLimit(const QByteArray& data, qsizetype row) {
    const auto page = row / 4096 * 4096;
    if (row < page + 40 || page < 0 || page + 4096 > data.size()) {
        return -1;
    }
    const auto word = [&](qsizetype pos) {
        return qFromLittleEndian<quint16>(data.constData() + pos);
    };
    const int count = word(page + 24) & 8191;
    const auto heap = page + 40;
    auto limit = heap + word(page + 30);
    const auto footer = page + 4096 - ((count + 15) / 16) * 36;
    if (count < 1 || footer < heap || limit > footer || row >= limit) {
        return -1;
    }
    bool found = false;
    for (int i = 0; i < count; ++i) {
        const auto group = i / 16;
        const auto slot = i % 16;
        if (!(word(page + 4092 - group * 36) & (1 << slot))) {
            continue;
        }
        const auto start = heap + word(page + 4090 - group * 36 - 2 * slot);
        found |= start == row;
        if (start > row) {
            limit = std::min(limit, start);
        }
    }
    return found ? limit : -1;
}
}

CommentRows readComments(const QByteArray& data) {
    constexpr qsizetype pageSize = 4096;
    if (data.size() < pageSize || data.size() % pageSize ||
            qFromLittleEndian<quint32>(data.constData() + 4) != pageSize ||
            qFromLittleEndian<quint32>(data.constData() + 8) > 128) {
        return {};
    }
    CommentRows rows;
    try {
        kaitai::kstream stream(data.toStdString());
        Pdb db(&stream);
        QSet<quint32> visited;
        for (auto* table : *db.tables()) {
            if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
                continue;
            }
            auto* ref = table->first_page();
            for (;;) {
                auto index = ref->index();
                if (!index || index >= data.size() / pageSize || visited.contains(index)) {
                    return {};
                }
                visited.insert(index);
                auto* page = ref->body();
                if (page->page_index() != index || page->type() != Pdb::PAGE_TYPE_TRACKS) {
                    return {};
                }
                if (page->is_data_page()) {
                    for (auto* group : *page->row_groups()) {
                        for (auto* row : *group->rows()) {
                            if (!row->present()) {
                                continue;
                            }
                            auto* track = static_cast<Pdb::track_row_t*>(row->body());
                            if (rows.contains(track->id())) {
                                return {};
                            }
                            CommentRow item{decode(track->title()), decode(track->comment())};
                            item.rowOffset = pageSize * index + row->row_base();
                            const auto& offsets = *track->ofs_strings();
                            const auto start = row->row_base() + offsets.at(16);
                            const auto pos = pageSize * index + start;
                            const auto length = item.comment.size();
                            if (length <= 126 && printable(item.comment) &&
                                    offsets.at(16) >= 136 && offsets.at(17) - offsets.at(16) == length + 1 &&
                                    start >= 40 && start + length < pageSize &&
                                    quint8(data.at(pos)) == 2 * (length + 1) + 1 &&
                                    data.mid(pos + 1, length) == item.comment.toLatin1()) {
                                item.offset = pos + 1;
                            }
                            rows.insert(track->id(), item);
                        }
                    }
                }
                if (index == table->last_page()->index()) {
                    break;
                }
                ref = page->next_page();
            }
        }
    } catch (const std::exception&) {
        return {};
    }
    return rows;
}

static QByteArray editStringField(const QByteArray& data, quint32 id,
        const QString& value, bool enabled, bool title) {
    const auto encoded = encodeString(value);
    if (!enabled || (title && value.isEmpty()) || encoded.isEmpty()) {
        return {};
    }
    auto expected = readComments(data);
    auto it = expected.find(id);
    if (it == expected.end() || it->rowOffset < 0 || (title ? it->title : it->comment) == value) {
        return {};
    }
    const auto word = [&](qsizetype pos) {
        return qFromLittleEndian<quint16>(data.constData() + pos);
    };
    const auto row = it->rowOffset;
    const auto page = row / 4096 * 4096;
    const int count = word(page + 24) & 8191;
    const auto heap = page + 40;
    auto boundary = heap + word(page + 30);
    if (count < 1 || count > 16 || boundary > page + 4060 || row + 136 > boundary) {
        return {};
    }
    const auto mask = word(page + 4092);
    bool found = false;
    for (int i = 0; i < count; ++i) {
        if (!(mask & (1 << i))) {
            continue;
        }
        const auto start = heap + word(page + 4090 - 2 * i);
        found |= start == row;
        if (start > row) {
            boundary = std::min(boundary, start);
        }
    }
    if (!found) {
        return {};
    }
    const int fieldIndex = title ? 17 : 16;
    const auto tag = row + word(row + 94 + fieldIndex * 2);
    const auto length = stringSizeAt(data, tag, boundary);
    if (!length || tag < row + 136) {
        return {};
    }
    const auto delta = encoded.size() - length;
    auto end = tag + length;
    for (int i = fieldIndex + 1; i <= 20; ++i) {
        const auto start = row + word(row + 94 + i * 2);
        if (start < end || start > boundary ||
                !std::all_of(data.cbegin() + end, data.cbegin() + start, [](char c) { return c == 0; })) {
            return {};
        }
        const auto size = stringSizeAt(data, start, boundary);
        if (!size) {
            return {};
        }
        end = start + size;
    }
    if (end > boundary || delta > boundary - end ||
            !std::all_of(data.cbegin() + end, data.cbegin() + boundary, [](char c) { return c == 0; })) {
        return {};
    }
    auto edited = data;
    edited.replace(tag + encoded.size(), end - (tag + length),
            data.mid(tag + length, end - (tag + length)));
    if (delta < 0) {
        std::fill(edited.begin() + end + delta, edited.begin() + end, 0);
    }
    edited.replace(tag, encoded.size(), encoded);
    for (int i = fieldIndex + 1; i <= 20; ++i) {
        auto* field = edited.data() + row + 94 + i * 2;
        qToLittleEndian<quint16>(quint16(word(row + 94 + i * 2) + delta), field);
    }
    if (title) {
        it->title = value;
    } else {
        it->comment = value;
        it->offset = printable(value) && value.size() <= 126 ? tag + 1 : -1;
    }
    return readComments(edited) == expected ? edited : QByteArray{};
}

QByteArray editTitle(const QByteArray& data, quint32 id, const QString& value, bool enabled) {
    return editStringField(data, id, value, enabled, true);
}

namespace {
bool readReferenceName(const QByteArray& data, qsizetype row, bool artist, bool album,
        QString* name, qsizetype* writablePosition = nullptr) {
    const auto limit = rowLimit(data, row);
    auto pos = row + 4;
    bool writable = true;
    if (artist || album) {
        const auto search = row + (artist ? 8 : 20);
        const auto size = stringSizeAt(data, search, limit);
        if (!size || search + size >= limit) {
            return false;
        }
        const auto offset = search + size;
        if (artist && qFromLittleEndian<quint16>(data.constData() + row) == 0x64) {
            if (offset + 3 > limit) {
                return false;
            }
            pos = row + qFromLittleEndian<quint16>(data.constData() + offset + 1);
            if (pos < offset + 3) {
                return false;
            }
        } else {
            pos = row + quint8(data.at(offset));
            if (pos <= offset || pos >= limit || pos > offset + 4 ||
                    !std::all_of(data.cbegin() + offset + 1, data.cbegin() + pos,
                            [](char c) { return c == 0; })) {
                return false;
            }
        }
        writable = size == 1;
    }
    const auto length = stringSizeAt(data, pos, limit);
    if (!length) {
        return false;
    }
    kaitai::kstream stream(data.mid(pos, length).toStdString());
    Pdb::device_sql_string_t value(&stream);
    *name = decode(&value);
    if (writablePosition && writable) {
        *writablePosition = pos;
    }
    return true;
}
}

QByteArray editReference(const QByteArray& data,
        quint32 id,
        ReferenceField field,
        const QString& previous,
        const QString& value,
        bool enabled) {
    if (!enabled || value.isEmpty() || previous == value || !readComments(data).contains(id)) {
        return {};
    }
    const bool artist = field == ReferenceField::Artist;
    const bool album = field == ReferenceField::Album;
    const auto referenceType = artist ? Pdb::PAGE_TYPE_ARTISTS
                                    : album ? Pdb::PAGE_TYPE_ALBUMS : Pdb::PAGE_TYPE_GENRES;
    QMap<quint32, QString> names;
    QMap<quint32, qsizetype> namePositions;
    QMap<quint32, qsizetype> nameRows;
    QMap<quint32, int> uses;
    qsizetype position = -1;
    quint32 oldReference = 0;
    try {
        kaitai::kstream stream(data.toStdString());
        Pdb db(&stream);
        for (auto* table : *db.tables()) {
            const auto type = table->type();
            if (type != Pdb::PAGE_TYPE_TRACKS && type != referenceType &&
                    !(artist && type == Pdb::PAGE_TYPE_ALBUMS)) {
                continue;
            }
            auto* ref = table->first_page();
            QSet<quint32> visited;
            for (;;) {
                const auto index = ref->index();
                if (!index || index >= data.size() / 4096 || visited.contains(index)) {
                    return {};
                }
                visited.insert(index);
                auto* page = ref->body();
                if (page->page_index() != index || page->type() != type) {
                    return {};
                }
                if (page->is_data_page()) {
                    for (auto* group : *page->row_groups()) {
                        for (auto* row : *group->rows()) {
                            if (!row->present()) {
                                continue;
                            }
                            if (type == Pdb::PAGE_TYPE_TRACKS) {
                                auto* track = static_cast<Pdb::track_row_t*>(row->body());
                                const auto reference = artist ? track->artist_id()
                                        : album ? track->album_id() : track->genre_id();
                                ++uses[reference];
                                if (artist) {
                                    ++uses[track->composer_id()];
                                    ++uses[track->original_artist_id()];
                                    ++uses[track->remixer_id()];
                                }
                                if (track->id() == id) {
                                    if (position >= 0) {
                                        return {};
                                    }
                                    position = qsizetype(index) * 4096 + row->row_base() +
                                            (artist ? 0x44 : album ? 0x40 : 0x3c);
                                    oldReference = artist ? track->artist_id()
                                                          : album ? track->album_id() : track->genre_id();
                                }
                            } else if (type != referenceType) {
                                auto* record = static_cast<Pdb::album_row_t*>(row->body());
                                ++uses[record->artist_id()];
                            } else {
                                const auto key = artist
                                        ? static_cast<Pdb::artist_row_t*>(row->body())->id()
                                        : album ? static_cast<Pdb::album_row_t*>(row->body())->id()
                                                : static_cast<Pdb::genre_row_t*>(row->body())->id();
                                const auto base = qsizetype(index) * 4096 + row->row_base();
                                QString name;
                                qsizetype namePos = -1;
                                if (names.contains(key) ||
                                        !readReferenceName(data, base, artist, album, &name, &namePos)) {
                                    return {};
                                }
                                names.insert(key, name);
                                if (namePos >= 0) {
                                    namePositions.insert(key, namePos);
                                    nameRows.insert(key, qsizetype(index) * 4096 + row->row_base());
                                }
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
    } catch (const std::exception&) {
        return {};
    }
    if (position < 0 || position + 4 > data.size() ||
            qFromLittleEndian<quint32>(data.constData() + position) != oldReference ||
            !names.contains(oldReference) || names.value(oldReference) != previous) {
        return {};
    }
    quint32 newReference = 0;
    int matches = 0;
    for (auto it = names.cbegin(); it != names.cend(); ++it) {
        if (it.value() == value) {
            newReference = it.key();
            ++matches;
        }
    }
    if (matches == 0 && oldReference != 0 && uses.value(oldReference) == 1 &&
            namePositions.contains(oldReference)) {
        const auto pos = namePositions.value(oldReference);
        const auto row = nameRows.value(oldReference, -1);
        const auto limit = rowLimit(data, row);
        const auto length = stringSizeAt(data, pos, limit);
        const auto encoded = encodeString(value);
        if (pos < row + (artist ? 10 : album ? 18 : 4) ||
                !length || encoded.isEmpty() || encoded.size() > limit - pos ||
                !std::all_of(data.cbegin() + pos + length, data.cbegin() + limit,
                        [](char c) { return c == 0; })) {
            return {};
        }
        auto edited = data;
        std::fill(edited.begin() + pos, edited.begin() + pos + std::max(length, encoded.size()), 0);
        edited.replace(pos, encoded.size(), encoded);
        return edited;
    }
    if (matches != 1) {
        return {};
    }
    auto edited = data;
    qToLittleEndian(newReference, edited.data() + position);
    return edited;
}

namespace {
struct LegacyTrackReferences {
    QString path;
    std::array<QString, 3> names;
    bool operator==(const LegacyTrackReferences&) const = default;
};

bool readLegacyReferences(const QByteArray& data, QMap<quint32, LegacyTrackReferences>* result) {
    if (readComments(data).isEmpty()) {
        return false;
    }
    QMap<quint32, std::array<quint32, 3>> ids;
    std::array<QMap<quint32, QString>, 3> names;
    QSet<int> types;
    try {
        kaitai::kstream stream(data.toStdString());
        Pdb db(&stream);
        for (auto* table : *db.tables()) {
            const auto type = table->type();
            int field = -1;
            if (type == Pdb::PAGE_TYPE_ARTISTS) {
                field = 0;
            } else if (type == Pdb::PAGE_TYPE_ALBUMS) {
                field = 1;
            } else if (type == Pdb::PAGE_TYPE_GENRES) {
                field = 2;
            } else if (type != Pdb::PAGE_TYPE_TRACKS) {
                continue;
            }
            if (types.contains(static_cast<int>(type))) {
                return false;
            }
            types.insert(static_cast<int>(type));
            QSet<quint32> visited;
            auto* ref = table->first_page();
            for (;;) {
                const auto index = ref->index();
                if (!index || index >= data.size() / 4096 || visited.contains(index)) {
                    return false;
                }
                visited.insert(index);
                auto* page = ref->body();
                if (page->page_index() != index || page->type() != type) {
                    return false;
                }
                if (page->is_data_page()) {
                    for (auto* group : *page->row_groups()) {
                        for (auto* row : *group->rows()) {
                            if (!row->present()) {
                                continue;
                            }
                            if (field < 0) {
                                auto* track = static_cast<Pdb::track_row_t*>(row->body());
                                if (ids.contains(track->id())) {
                                    return false;
                                }
                                ids.insert(track->id(), {track->artist_id(), track->album_id(), track->genre_id()});
                                result->insert(track->id(), {decode(track->file_path()), {}});
                            } else {
                                const auto id = field == 0 ? static_cast<Pdb::artist_row_t*>(row->body())->id()
                                        : field == 1 ? static_cast<Pdb::album_row_t*>(row->body())->id()
                                                     : static_cast<Pdb::genre_row_t*>(row->body())->id();
                                if (names[field].contains(id)) {
                                    return false;
                                }
                                QString name;
                                if (!readReferenceName(data, qsizetype(index) * 4096 + row->row_base(),
                                            field == 0, field == 1, &name)) {
                                    return false;
                                }
                                names[field].insert(id, name);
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
        for (auto it = ids.cbegin(); it != ids.cend(); ++it) {
            for (int field = 0; field < 3; ++field) {
                const auto id = it.value()[field];
                if (id && !names[field].contains(id)) {
                    return false;
                }
                if (id) {
                    (*result)[it.key()].names[field] = names[field].value(id);
                }
            }
        }
    } catch (const std::exception&) {
        return false;
    }
    return !ids.isEmpty();
}

QString normalizedDevicePath(QString path) {
    path.replace(QChar('\\'), QChar('/'));
    if (path.isEmpty() || path.contains(QChar::Null) || path.contains(QChar(':')) ||
            path.split(QChar('/')).contains(QStringLiteral(".."))) {
        return {};
    }
    if (!path.startsWith(QChar('/'))) {
        path.prepend(QChar('/'));
    }
    return QDir::cleanPath(path);
}
}

QString legacyMediaPath(const QByteArray& data, quint32 id) {
    QMap<quint32, LegacyTrackReferences> tracks;
    return readLegacyReferences(data, &tracks) ? tracks.value(id).path : QString{};
}

QByteArray editLegacyMediaPath(const QByteArray& data, quint32 id,
        const QString& previous, const QString& value) {
    const auto encoded = encodeString(value);
    if (previous.isEmpty() || value.isEmpty() || previous == value || encoded.isEmpty() ||
            normalizedDevicePath(previous).isEmpty() || normalizedDevicePath(value).isEmpty()) {
        return {};
    }
    auto expected = QMap<quint32, LegacyTrackReferences>{};
    if (!readLegacyReferences(data, &expected) || !expected.contains(id) ||
            expected.value(id).path != previous) {
        return {};
    }
    qsizetype row = -1;
    try {
        kaitai::kstream stream(data.toStdString());
        Pdb db(&stream);
        for (auto* table : *db.tables()) {
            if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
                continue;
            }
            auto* ref = table->first_page();
            QSet<quint32> visited;
            for (;;) {
                const auto index = ref->index();
                if (!index || index >= data.size() / 4096 || visited.contains(index)) {
                    return {};
                }
                visited.insert(index);
                auto* page = ref->body();
                if (page->page_index() != index || page->type() != table->type()) {
                    return {};
                }
                if (page->is_data_page()) {
                    for (auto* group : *page->row_groups()) {
                        for (auto* entry : *group->rows()) {
                            if (entry->present() &&
                                    static_cast<Pdb::track_row_t*>(entry->body())->id() == id) {
                                if (row >= 0) {
                                    return {};
                                }
                                row = qsizetype(index) * 4096 + entry->row_base();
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
    } catch (const std::exception&) {
        return {};
    }
    const auto limit = rowLimit(data, row);
    if (row < 0 || limit < row + 136) {
        return {};
    }
    const auto offset = qFromLittleEndian<quint16>(data.constData() + row + 134);
    const auto pos = row + offset;
    const auto length = stringSizeAt(data, pos, limit);
    if (offset < 136 || !length || encoded.size() > limit - pos ||
            !std::all_of(data.cbegin() + pos + length,
                    data.cbegin() + pos + std::max(length, encoded.size()),
                    [](char c) { return c == 0; })) {
        return {};
    }
    auto edited = data;
    std::fill(edited.begin() + pos, edited.begin() + pos + std::max(length, encoded.size()), 0);
    edited.replace(pos, encoded.size(), encoded);
    expected[id].path = value;
    QMap<quint32, LegacyTrackReferences> actual;
    return readLegacyReferences(edited, &actual) && actual == expected ? edited : QByteArray{};
}

LegacyReferenceRepair repairLegacyReferences(const QByteArray& legacy,
        const OneLibraryContents& contents) {
    QMap<quint32, LegacyTrackReferences> expected;
    if (!contents.valid || !readLegacyReferences(legacy, &expected)) {
        return {};
    }
    const std::array<ReferenceField, 3> fields{
            ReferenceField::Artist, ReferenceField::Album, ReferenceField::Genre};
    const std::array<QString, 3> labels{
            QObject::tr("artist"), QObject::tr("album"), QObject::tr("genre")};
    QSet<quint32> seen;
    QByteArray repaired = legacy;
    QStringList changes;
    for (const auto& track : contents.tracks) {
        if (seen.contains(track.id)) {
            return {};
        }
        seen.insert(track.id);
        auto it = expected.find(track.id);
        if (it == expected.end()) {
            continue;
        }
        const auto path = normalizedDevicePath(track.path);
        if (path.isEmpty() || path != normalizedDevicePath(it->path)) {
            return {};
        }
        const std::array<QString, 3> desired{track.artist, track.album, track.genre};
        for (int field = 0; field < 3; ++field) {
            const auto previous = it->names[field];
            if (previous == desired[field]) {
                continue;
            }
            auto updated = editReference(repaired, track.id, fields[field], previous, desired[field], true);
            if (updated.isEmpty()) {
                return {};
            }
            repaired = std::move(updated);
            changes.push_back(QObject::tr("Track %1 (%2), %3: %4 → %5")
                                      .arg(track.id)
                                      .arg(track.title, labels[field], previous, desired[field]));
            it->names[field] = desired[field];
        }
    }
    QMap<quint32, LegacyTrackReferences> actual;
    if (!readLegacyReferences(repaired, &actual) || actual != expected) {
        return {};
    }
    return {true, repaired, changes};
}

enum class NumberField { Rating, Year, TrackNumber };

static QByteArray editNumber(const QByteArray& data, quint32 id, int previous,
        int value, bool enabled, NumberField field) {
    const bool year = field == NumberField::Year;
    const bool trackNumber = field == NumberField::TrackNumber;
    const int maximum = trackNumber ? std::numeric_limits<int>::max() : year ? 9999 : 5;
    if (!enabled || previous < 0 || (previous > maximum && !(year && previous == 65535)) ||
            value < 0 || value > maximum ||
            previous == value || !readComments(data).contains(id)) {
        return {};
    }
    try {
        kaitai::kstream stream(data.toStdString());
        Pdb db(&stream);
        for (auto* table : *db.tables()) {
            if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
                continue;
            }
            auto* ref = table->first_page();
            QSet<quint32> visited;
            for (;;) {
                const auto index = ref->index();
                if (!index || index >= data.size() / 4096 || visited.contains(index)) {
                    return {};
                }
                visited.insert(index);
                auto* page = ref->body();
                if (page->page_index() != index || page->type() != Pdb::PAGE_TYPE_TRACKS) {
                    return {};
                }
                if (page->is_data_page()) {
                    for (auto* group : *page->row_groups()) {
                        for (auto* row : *group->rows()) {
                            if (!row->present()) {
                                continue;
                            }
                            auto* track = static_cast<Pdb::track_row_t*>(row->body());
                            if (track->id() != id) {
                                continue;
                            }
                            const qsizetype pos = qsizetype(index) * 4096 + row->row_base() +
                                    (trackNumber ? 0x34 : year ? 0x50 : 0x59);
                            const int width = trackNumber ? 4 : year ? 2 : 1;
                            const quint32 current = trackNumber ? track->track_number()
                                    : year ? track->year() : track->rating();
                            if (pos < 0 || pos + width > data.size() || current != quint32(previous)) {
                                return {};
                            }
                            auto edited = data;
                            if (trackNumber) {
                                if (qFromLittleEndian<quint32>(data.constData() + pos) != quint32(previous)) {
                                    return {};
                                }
                                qToLittleEndian<quint32>(quint32(value), edited.data() + pos);
                            } else if (year) {
                                if (qFromLittleEndian<quint16>(data.constData() + pos) != previous) {
                                    return {};
                                }
                                qToLittleEndian<quint16>(quint16(value), edited.data() + pos);
                            } else {
                                if (quint8(data.at(pos)) != previous) {
                                    return {};
                                }
                                edited[pos] = char(value);
                            }
                            return edited;
                        }
                    }
                }
                if (index == table->last_page()->index()) {
                    break;
                }
                ref = page->next_page();
            }
        }
    } catch (const std::exception&) {
        return {};
    }
    return {};
}

QByteArray editRating(const QByteArray& data, quint32 id, int previous, int value, bool enabled) {
    return editNumber(data, id, previous, value, enabled, NumberField::Rating);
}

QByteArray editYear(const QByteArray& data, quint32 id, int previous, int value, bool enabled) {
    return editNumber(data, id, previous, value, enabled, NumberField::Year);
}

QByteArray editTrackNumber(const QByteArray& data, quint32 id, int previous, int value, bool enabled) {
    return editNumber(data, id, previous, value, enabled, NumberField::TrackNumber);
}

QByteArray editComment(const QByteArray& data, quint32 id, const QString& value, bool enabled) {
    return editStringField(data, id, value, enabled, false);
}
}

namespace mixxx::rekordbox {
namespace {
bool rekordboxIsClosed() {
#ifdef Q_OS_WIN
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    BOOL found = Process32FirstW(snapshot, &entry);
    while (found) {
        if (QString::fromWCharArray(entry.szExeFile).compare(
                    QStringLiteral("rekordbox.exe"), Qt::CaseInsensitive) == 0) {
            CloseHandle(snapshot);
            return false;
        }
        found = Process32NextW(snapshot, &entry);
    }
    const bool complete = GetLastError() == ERROR_NO_MORE_FILES;
    CloseHandle(snapshot);
    return complete;
#else
    return false;
#endif
}
}

static WriteTarget selectedWriteTarget(const QString& sourcePath) {
#ifdef Q_OS_WIN
    const auto path = QDir::cleanPath(sourcePath);
    if (path.size() < 3 || !path.at(0).isLetter() || path.at(1) != ':' ||
            (path.mid(1).compare(QStringLiteral(":/PIONEER/rekordbox/export.pdb"), Qt::CaseInsensitive) != 0 &&
                    path.mid(1).compare(QStringLiteral(":/PIONEER/rekordbox/exportLibrary.db"), Qt::CaseInsensitive) != 0)) {
        return {};
    }
    const auto root = QDir::toNativeSeparators(path.left(3)).toStdWString();
    DWORD serial = 0;
    if (GetDriveTypeW(root.c_str()) != DRIVE_REMOVABLE ||
            !GetVolumeInformationW(root.c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0)) {
        return {};
    }
    return {path, [root, serial] {
                DWORD current = 0;
                return GetDriveTypeW(root.c_str()) == DRIVE_REMOVABLE &&
                        GetVolumeInformationW(root.c_str(), nullptr, 0, &current, nullptr, nullptr, nullptr, 0) &&
                        current == serial;
            },
            rekordboxIsClosed};
#else
    Q_UNUSED(sourcePath);
    return {};
#endif
}

WriteTarget configuredWriteTarget(bool allowSelectedDevice) {
    if (!allowSelectedDevice) {
        return {};
    }
    const auto path = qEnvironmentVariable("MIXXX_REKORDBOX_WRITE_PATH");
    if (path.isEmpty()) {
        return {{}, {}, {}, allowSelectedDevice};
    }
    return {path, [path] {
#ifdef Q_OS_WIN
        const auto root = QDir::toNativeSeparators(path.left(3)).toStdWString();
        DWORD serial = 0;
        bool ok = false;
        const auto expected = qEnvironmentVariable("MIXXX_REKORDBOX_SERIAL").toUInt(&ok, 16);
        return ok && (path.mid(1) == QStringLiteral(":/PIONEER/rekordbox/export.pdb") ||
                             path.mid(1) == QStringLiteral(":/PIONEER/rekordbox/exportLibrary.db")) &&
                GetDriveTypeW(root.c_str()) == DRIVE_REMOVABLE &&
                GetVolumeInformationW(root.c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0) &&
                serial == expected;
#else
        return false;
#endif
    }, rekordboxIsClosed};
}

WriteTarget playlistWriteTarget(const QString& path, bool enabled) {
    const auto cleanPath = QDir::cleanPath(path);
    if (!enabled || cleanPath.size() < 3 || !cleanPath.at(0).isLetter() ||
            cleanPath.mid(1).compare(QStringLiteral(":/PIONEER/rekordbox/exportLibrary.db"),
                    Qt::CaseInsensitive) != 0) {
        return {};
    }
#ifdef Q_OS_WIN
    const auto configured = configuredWriteTarget(true);
    if (!configured.useSelectedDevice && configured.path.compare(cleanPath, Qt::CaseInsensitive) != 0) {
        return {};
    }
    struct DeviceIdentity {
        std::mutex mutex;
        WriteTarget target;
    };
    auto identity = std::make_shared<DeviceIdentity>();
    return {cleanPath, [identity, cleanPath, configured] {
                std::lock_guard<std::mutex> lock(identity->mutex);
                if (configured.matchesDevice && !configured.matchesDevice()) {
                    return false;
                }
                if (identity->target.path.isEmpty()) {
                    identity->target = selectedWriteTarget(cleanPath);
                }
                return identity->target.matchesDevice && identity->target.matchesDevice();
            },
            rekordboxIsClosed};
#else
    return {};
#endif
}

namespace {
bool matchesFile(const QString& path, const QByteArray& expected) {
    const ScopedTiming timing("file verification");
    QFile file(path);
    return file.open(QIODevice::ReadOnly) && file.size() == expected.size() &&
            file.readAll() == expected && file.error() == QFileDevice::NoError;
}

bool hasPendingChanges(const QString& path) {
    return path.endsWith(QStringLiteral(".db"), Qt::CaseInsensitive) &&
            hasOneLibrarySidecars(path);
}

bool replaceVerifiedSource(const WriteTarget& target,
        const QByteArray& oldData, const QByteArray& newData) {
    const ScopedTiming timing("file replacement");
    if (!target.matchesDevice() || QFileInfo(target.path).isSymLink()) {
        return false;
    }
    QSaveFile file(target.path);
    file.setDirectWriteFallback(false);
    return file.open(QIODevice::WriteOnly) && file.write(newData) == newData.size() &&
            file.flush() && target.matchesDevice() && matchesFile(target.path, oldData) &&
            !hasPendingChanges(target.path) && file.commit();
}

bool persistVerifiedSource(const WriteTarget& target, const QByteArray& bytes,
        const QByteArray& edited, const std::function<bool()>& updateLocal, QString* error) {
    const ScopedTiming timing("persist and verify");
    if (target.readyToWrite && !target.readyToWrite()) {
        if (error) {
            *error = QObject::tr("rekordbox opened during the save. No USB changes were made.");
        }
        return false;
    }
    if (hasPendingChanges(target.path)) {
        if (error) {
            *error = QObject::tr("OneLibrary has pending SQLite files. Close rekordbox, "
                                "let it finish saving, then reload the device before editing.");
        }
        return false;
    }
    if (!replaceVerifiedSource(target, bytes, edited)) {
        if (error) {
            *error = QObject::tr("USB replacement failed. Verify the device before retrying.");
        }
        return false;
    }
    if (target.matchesDevice() && matchesFile(target.path, edited) && !hasPendingChanges(target.path) &&
            (!updateLocal || updateLocal())) {
        qInfo() << "Verified Rekordbox USB edit.";
        return true;
    }
    const bool restored = target.matchesDevice() && !hasPendingChanges(target.path) &&
            (matchesFile(target.path, bytes) ||
                    (replaceVerifiedSource(target, edited, bytes) && matchesFile(target.path, bytes)));
    if (error && (!restored || error->isEmpty())) {
        *error = restored ? QObject::tr("Save failed. The original database was restored.")
                          : QObject::tr("Could not verify rollback. Stop using this drive and check the database.");
    }
    return false;
}
}
}

namespace mixxx::rekordbox {
#ifdef MIXXX_REKORDBOX_ONELIBRARY
LegacyReview prepareLegacyReview(const WriteTarget& target) {
    if (target.path.isEmpty() || !target.matchesDevice || !target.matchesDevice() ||
            !target.readyToWrite || !target.readyToWrite() || hasPendingChanges(target.path)) {
        return {};
    }
    const auto read = [](const QString& path, qint64 limit) -> QByteArray {
        const QFileInfo info(path);
        QFile file(path);
        if (info.isSymLink() || info.canonicalFilePath().compare(path, Qt::CaseInsensitive) != 0 ||
                !file.open(QIODevice::ReadOnly) || file.size() > limit) {
            return {};
        }
        const auto bytes = file.read(limit + 1);
        return file.error() == QFileDevice::NoError && bytes.size() == file.size() &&
                        bytes.size() <= limit ? bytes : QByteArray{};
    };
    LegacyReview review;
    review.original = read(QFileInfo(target.path).dir().filePath(QStringLiteral("export.pdb")), 32 * 1024 * 1024);
    review.library = read(target.path, 256 * 1024 * 1024);
    review.plan = repairLegacyReferences(review.original, readOneLibrary(review.library));
    return review;
}

bool saveLegacyReview(const WriteTarget& target, const LegacyReview& review,
        const QString& directory, QString* error) {
    const auto fail = [&] {
        if (error) {
            *error = QObject::tr("The library is busy or changed during review. Reload the device and try again.");
        }
        return false;
    };
    if (!review.plan.valid || !target.matchesDevice || !target.readyToWrite) {
        return fail();
    }
    auto legacy = target;
    legacy.path = QFileInfo(target.path).dir().filePath(QStringLiteral("export.pdb"));
    QLockFile lock(QDir(directory).filePath(QStringLiteral("write.lock")));
    const auto unchanged = [&] {
        return target.matchesDevice() && target.readyToWrite() && !hasPendingChanges(target.path) &&
                matchesFile(target.path, review.library);
    };
    if (!QDir().mkpath(directory) || !lock.tryLock(0) || !unchanged() ||
            !matchesFile(legacy.path, review.original)) {
        return fail();
    }
    return persistVerifiedSource(legacy, review.original, review.plan.repaired, unchanged, error);
}
#endif

bool savePlaylistChanges(const WriteTarget& target, const QByteArray& original,
        const QByteArray& edited, const QString& settingsDirectory, QString* error) {
    const ScopedTiming timing("playlist save validation and persistence");
    if (error) {
        error->clear();
    }
    const auto fail = [&](const QString& message) {
        if (error) {
            *error = message;
        }
        return false;
    };
    if (target.path.isEmpty() || !target.path.endsWith(QStringLiteral(".db"), Qt::CaseInsensitive) ||
            !QDir::isAbsolutePath(target.path) || QFileInfo(target.path).isSymLink() ||
            QFileInfo(target.path).canonicalFilePath().compare(target.path, Qt::CaseInsensitive) != 0 ||
            !target.matchesDevice || !target.matchesDevice() || !target.readyToWrite ||
            !target.readyToWrite()) {
        return fail(QObject::tr("The authorized USB device is unavailable or rekordbox is open."));
    }
    if (settingsDirectory.isEmpty() || !QDir::isAbsolutePath(settingsDirectory) ||
            !QDir().mkpath(settingsDirectory)) {
        return fail(QObject::tr("The local working directory could not be created."));
    }
    QLockFile lock(QDir(settingsDirectory).filePath(QStringLiteral("write.lock")));
    if (!lock.tryLock(0)) {
        return fail(QObject::tr("The library is busy. Try again after the current save finishes."));
    }
    if (hasPendingChanges(target.path)) {
        return fail(QObject::tr("OneLibrary has pending SQLite files. Close rekordbox, "
                               "let it finish saving, then reload the device before editing."));
    }
    if (original.isEmpty() || edited.isEmpty() || original == edited ||
            original.size() > 256 * 1024 * 1024 || edited.size() > 256 * 1024 * 1024 ||
            !matchesFile(target.path, original)) {
        return fail(QObject::tr("The USB database changed. Reload the device before editing."));
    }
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (!readOneLibrary(original).valid || !readOneLibrary(edited).valid) {
        return fail(QObject::tr("The OneLibrary database could not be validated."));
    }
#else
    return fail(QObject::tr("OneLibrary editing is unavailable in this build."));
#endif
    return persistVerifiedSource(target, original, edited, {}, error);
}

static QString saveInlineField(const QSqlDatabase& database,
        int localId,
        const QString& previous,
        const QString& value,
        const QString& directory,
        bool enabled,
        const WriteTarget& requestedTarget,
        QString* error,
        const QString& column) {
    const ScopedTiming timing("metadata save");
    const bool rating = column == QStringLiteral("rating");
    const bool year = column == QStringLiteral("year");
    const bool trackNumber = column == QStringLiteral("tracknumber");
    const bool numeric = rating || year || trackNumber;
    if (error) {
        error->clear();
    }
    if (!enabled || directory.isEmpty() || !QDir(directory).isAbsolute() || previous == value) {
        return {};
    }
    QSqlQuery query(database);
    query.prepare(QStringLiteral("SELECT rb_id, title, %1, pdb_path FROM rekordbox_library WHERE id = ?").arg(column));
    query.addBindValue(localId);
    if (!query.exec() || !query.next() || query.value(2).toString() != previous) {
        if (error) {
            *error = QObject::tr("The library entry changed. Refresh the device and try again.");
        }
        return {};
    }
    const auto id = static_cast<quint32>(query.value(0).toInt());
    const auto title = query.value(1).toString();
    const auto path = query.value(3).toString();
    query.finish();
    auto target = requestedTarget;
    if (target.useSelectedDevice) {
        target = selectedWriteTarget(path);
        target.moveMedia = requestedTarget.moveMedia;
        if (target.path.isEmpty()) {
            if (error) {
                *error = QObject::tr("The selected library is not a supported removable USB export.");
            }
            return {};
        }
    }
    const bool direct = !target.path.isEmpty();
    if (direct && target.readyToWrite && !target.readyToWrite()) {
        if (error) {
            *error = QObject::tr("Close rekordbox before writing to the USB library.");
        }
        return {};
    }
    QLockFile lock(QDir(directory).filePath(QStringLiteral("write.lock")));
    if (direct && (!target.matchesDevice || !target.matchesDevice() ||
                          QDir::cleanPath(path) != target.path ||
                          QFileInfo(path).canonicalFilePath().compare(target.path, Qt::CaseInsensitive) != 0 ||
                          !QDir().mkpath(directory) || !lock.tryLock(0))) {
        if (error) {
            *error = QObject::tr("The selected library is not the authorized test device or is busy.");
        }
        return {};
    }
    const auto checkPendingChanges = [&] {
        if (!hasPendingChanges(path)) {
            return false;
        }
        if (error) {
            *error = QObject::tr("OneLibrary has pending SQLite files. Close rekordbox, "
                                 "let it finish saving, then reload the device before editing.");
        }
        return true;
    };
    if (checkPendingChanges()) {
        return {};
    }
    QFile source(path);
    const bool oneLibrary = path.endsWith(QStringLiteral(".db"), Qt::CaseInsensitive);
    if (!source.open(QIODevice::ReadOnly) || source.size() > (oneLibrary ? 256 : 32) * 1024 * 1024) {
        return {};
    }
    const auto bytes = [&] {
        const ScopedTiming readTiming("read source file");
        return source.readAll();
    }();
    if (bytes.size() != source.size() || source.error() != QFileDevice::NoError) {
        return {};
    }
    source.close();
    if (checkPendingChanges()) {
        return {};
    }
    bool matches = false;
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    OneLibraryContents oneLibraryContents;
    if (oneLibrary) {
        oneLibraryContents = readOneLibrary(bytes);
        for (const auto& track : oneLibraryContents.tracks) {
            if (track.id == id && track.title == title &&
                    (column != QStringLiteral("comment") || track.comment == previous)) {
                matches = true;
                break;
            }
        }
    } else
#endif
    if (!oneLibrary) {
        const auto rows = readComments(bytes);
        const auto row = rows.value(id);
        matches = rows.contains(id) && row.title == title &&
                (column != QStringLiteral("comment") || row.comment == previous);
    }
    if (!matches) {
        if (error) {
            *error = QObject::tr("The USB database changed. Reload the device before editing.");
        }
        return {};
    }
    bool oldOk = false, newOk = false;
    const int oldRating = previous.toInt(&oldOk), newRating = value.toInt(&newOk);
    QByteArray edited;
    QString oldMediaPath;
    QString newMediaPath;
    QString oldFile;
    QString newFile;
    QDir mediaRoot;
    WriteTarget legacyTarget;
    QByteArray legacyBytes;
    QByteArray legacyEdited;
    const bool moveRequested = direct && target.moveMedia &&
            (column == QStringLiteral("artist") || column == QStringLiteral("album"));
    if (moveRequested && !oneLibrary) {
        oldMediaPath = legacyMediaPath(bytes, id);
        QMap<quint32, LegacyTrackReferences> tracks;
        if (!readLegacyReferences(bytes, &tracks)) {
            return {};
        }
        for (auto it = tracks.cbegin(); it != tracks.cend(); ++it) {
            if (it.key() != id && normalizedDevicePath(it->path).compare(
                        normalizedDevicePath(oldMediaPath), Qt::CaseInsensitive) == 0) {
                if (error) {
                    *error = QObject::tr("Another track uses the same audio file. The file was not moved.");
                }
                return {};
            }
        }
    }
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (oneLibrary) {
        if (moveRequested) {
            for (const auto& track : oneLibraryContents.tracks) {
                if (track.id == id) {
                    oldMediaPath = track.path;
                    break;
                }
            }
            for (const auto& track : oneLibraryContents.tracks) {
                if (track.id != id && track.path.compare(oldMediaPath, Qt::CaseInsensitive) == 0) {
                    if (error) {
                        *error = QObject::tr("Another track uses the same audio file. The file was not moved.");
                    }
                    return {};
                }
            }
        }
    }
#endif
    if (moveRequested) {
            newMediaPath = renamedMediaPath(oldMediaPath, column == QStringLiteral("artist"), previous, value);
            mediaRoot = QFileInfo(path).dir();
            if (!mediaRoot.cdUp() || !mediaRoot.cdUp() || newMediaPath.isEmpty()) {
                if (error) {
                    *error = QObject::tr("The track does not use the supported Contents/Artist/Album layout.");
                }
                return {};
            }
            const auto exports = findExportPaths(mediaRoot);
            if (!oneLibrary && !exports.oneLibrary.isEmpty()) {
                if (error) {
                    *error = QObject::tr("This device also contains OneLibrary. Open it in a build with OneLibrary support to move files.");
                }
                return {};
            }
            if (oneLibrary) {
                const auto legacyPath = exports.legacy;
                if (!legacyPath.isEmpty()) {
                    legacyTarget = target;
                    legacyTarget.path = legacyPath;
                    QFile legacyFile(legacyPath);
                    if (QFileInfo(legacyPath).isSymLink() || !legacyFile.open(QIODevice::ReadOnly) ||
                            legacyFile.size() > 32 * 1024 * 1024) {
                        return {};
                    }
                    legacyBytes = legacyFile.readAll();
                    if (legacyBytes.size() != legacyFile.size()) {
                        return {};
                    }
                    legacyFile.close();
                    const auto legacyPathValue = legacyMediaPath(legacyBytes, id);
                    if (normalizedDevicePath(legacyPathValue) != normalizedDevicePath(oldMediaPath)) {
                        if (error) {
                            *error = QObject::tr("The legacy and OneLibrary track paths disagree. Reload the device.");
                        }
                        return {};
                    }
                    auto legacyNewPath = newMediaPath;
                    if (!legacyPathValue.startsWith(QLatin1Char('/'))) {
                        legacyNewPath.remove(0, legacyNewPath.startsWith(QLatin1Char('/')) ? 1 : 0);
                    } else if (!legacyNewPath.startsWith(QLatin1Char('/'))) {
                        legacyNewPath.prepend(QLatin1Char('/'));
                    }
                    if (legacyPathValue.contains(QLatin1Char('\\'))) {
                        legacyNewPath.replace(QLatin1Char('/'), QLatin1Char('\\'));
                    }
                    legacyEdited = editLegacyMediaPath(legacyBytes, id, legacyPathValue, legacyNewPath);
                    const auto field = column == QStringLiteral("artist") ? ReferenceField::Artist : ReferenceField::Album;
                    legacyEdited = editReference(legacyEdited, id, field, previous, value, true);
                    if (legacyEdited.isEmpty()) {
                        if (error) {
                            *error = QObject::tr("The legacy export cannot safely represent this edit within its existing rows.");
                        }
                        return {};
                    }
                }
            }
            oldFile = resolveOneLibraryPath(mediaRoot, oldMediaPath);
            newFile = resolveOneLibraryPath(mediaRoot, newMediaPath);
            if (!isDeviceMediaPath(mediaRoot, oldMediaPath) || !isDeviceMediaPath(mediaRoot, newMediaPath) ||
                    !QFileInfo(oldFile).isFile() || QFileInfo(oldFile).isSymLink() ||
                    QFileInfo::exists(newFile) || QFileInfo(newFile).isSymLink()) {
                if (error) {
                    *error = QObject::tr("The source is unavailable or the destination already exists or is unsafe.");
                }
                return {};
            }
    }
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (oneLibrary) {
        if (moveRequested) {
            edited = editOneLibrary(bytes, id, column, previous, value, oldMediaPath, newMediaPath);
        } else {
            edited = editOneLibrary(bytes, id, column, previous, value);
        }
    } else
#endif
    if (moveRequested && !oneLibrary) {
        auto legacyNewPath = newMediaPath;
        if (!oldMediaPath.startsWith(QLatin1Char('/')) && legacyNewPath.startsWith(QLatin1Char('/'))) {
            legacyNewPath.remove(0, 1);
        }
        if (oldMediaPath.contains(QLatin1Char('\\'))) {
            legacyNewPath.replace(QLatin1Char('/'), QLatin1Char('\\'));
        }
        const auto field = column == QStringLiteral("artist") ? ReferenceField::Artist : ReferenceField::Album;
        edited = editReference(editLegacyMediaPath(bytes, id, oldMediaPath, legacyNewPath),
                id, field, previous, value, enabled);
    } else if (numeric) {
        if (oldOk && newOk) {
            edited = trackNumber ? editTrackNumber(bytes, id, oldRating, newRating, enabled)
                    : year ? editYear(bytes, id, oldRating, newRating, enabled)
                           : editRating(bytes, id, oldRating, newRating, enabled);
        }
    } else if (column == QStringLiteral("title")) {
        edited = editTitle(bytes, id, value, enabled);
    } else if (column == QStringLiteral("artist") || column == QStringLiteral("genre") ||
            column == QStringLiteral("album")) {
        const auto field = column == QStringLiteral("artist") ? ReferenceField::Artist
                : column == QStringLiteral("album") ? ReferenceField::Album : ReferenceField::Genre;
        edited = editReference(bytes, id, field, previous, value, enabled);
    } else {
        edited = editComment(bytes, id, value, enabled);
    }
    if (edited.isEmpty()) {
        if (error) {
            if (oneLibrary) {
                *error = QObject::tr("The OneLibrary edit could not be validated. Refresh the device and check the field value.");
            } else if (column == QStringLiteral("artist") || column == QStringLiteral("genre") ||
                    column == QStringLiteral("album")) {
                *error = QObject::tr("Choose a unique existing %1 name, or a name that fits an entry used only by this track.")
                                 .arg(column);
            } else if (numeric) {
                *error = QObject::tr("Check the numeric value and reload the device if the original value changed.");
            } else {
                *error = QObject::tr("The text could not be saved safely. It may exceed the space available in this track's database row.");
            }
        }
        return {};
    }
    if (!QDir().mkpath(directory)) {
        if (error) {
            *error = QObject::tr("The local working directory could not be created.");
        }
        return {};
    }
    if (direct) {
        bool moved = false;
        if (!newFile.isEmpty()) {
            if (!target.matchesDevice() || (target.readyToWrite && !target.readyToWrite()) ||
                    !matchesFile(path, bytes) || hasPendingChanges(path) ||
                    !QDir().mkpath(QFileInfo(newFile).absolutePath()) ||
                    !isDeviceMediaPath(mediaRoot, newMediaPath) ||
                    !QFile::rename(oldFile, newFile)) {
                if (error) {
                    *error = QObject::tr("The audio file could not be moved. No library changes were made.");
                }
                return {};
            }
            moved = true;
        }
        const auto updateLocal = [&] {
            query.prepare(moved
                            ? QStringLiteral("UPDATE rekordbox_library SET %1 = ?, location = ? WHERE id = ? AND %1 = ? AND pdb_path = ? AND location = ?").arg(column)
                            : QStringLiteral("UPDATE rekordbox_library SET %1 = ? WHERE id = ? AND %1 = ? AND pdb_path = ?").arg(column));
            query.addBindValue(numeric ? QVariant(value.toInt()) : QVariant(value));
            if (moved) {
                query.addBindValue(newFile);
            }
            query.addBindValue(localId);
            query.addBindValue(numeric ? QVariant(previous.toInt()) : QVariant(previous));
            query.addBindValue(path);
            if (moved) {
                query.addBindValue(oldFile);
            }
            return query.exec() && query.numRowsAffected() == 1;
        };
        const bool saved = persistVerifiedSource(target, bytes, edited, [&] {
            if (!legacyEdited.isEmpty()) {
                return persistVerifiedSource(legacyTarget, legacyBytes, legacyEdited, updateLocal, error);
            }
            return updateLocal();
        }, error);
        if (!saved && moved) {
            if (!target.matchesDevice() || !matchesFile(path, bytes) ||
                    QFileInfo::exists(oldFile) || !QFile::rename(newFile, oldFile)) {
                if (error) {
                    *error = QObject::tr("The save failed and the audio move could not be rolled back. Check the device before editing again.");
                }
            }
        }
        return saved ? path : QString{};
    }
    QTemporaryFile copy(QDir(directory).filePath(oneLibrary ? QStringLiteral("mixxx-onelibrary-XXXXXX.db")
                                                             : QStringLiteral("mixxx-comments-XXXXXX.pdb")));
    if (!copy.open() || copy.write(edited) != edited.size() || !copy.flush() ||
            !copy.seek(0) || copy.readAll() != edited) {
        return {};
    }
    query.prepare(QStringLiteral("UPDATE rekordbox_library SET pdb_path = ?, %1 = CASE WHEN id = ? THEN ? ELSE %1 END WHERE pdb_path = ? AND EXISTS (SELECT 1 FROM rekordbox_library WHERE id = ? AND pdb_path = ? AND %1 = ?)").arg(column));
    query.addBindValue(copy.fileName());
    query.addBindValue(localId);
    query.addBindValue(numeric ? QVariant(value.toInt()) : QVariant(value));
    query.addBindValue(path);
    query.addBindValue(localId);
    query.addBindValue(path);
    query.addBindValue(numeric ? QVariant(previous.toInt()) : QVariant(previous));
    if (!query.exec() || query.numRowsAffected() < 1) {
        return {};
    }
    copy.setAutoRemove(false);
    return copy.fileName();
}
}

QString mixxx::rekordbox::saveInlineComment(const QSqlDatabase& db, int id, const QString& previous, const QString& value, const QString& directory, bool enabled, const WriteTarget& target, QString* error) {
    return saveInlineField(db, id, previous, value, directory, enabled, target, error, QStringLiteral("comment"));
}
QString mixxx::rekordbox::saveInlineRating(const QSqlDatabase& db, int id, int previous, int value, const QString& directory, bool enabled, const WriteTarget& target, QString* error) {
    return saveInlineField(db, id, QString::number(previous), QString::number(value), directory, enabled, target, error, QStringLiteral("rating"));
}
QString mixxx::rekordbox::saveInlineYear(const QSqlDatabase& db, int id, int previous,
        int value, const QString& directory, bool enabled, const WriteTarget& target, QString* error) {
    return saveInlineField(db, id, QString::number(previous), QString::number(value),
            directory, enabled, target, error, QStringLiteral("year"));
}
QString mixxx::rekordbox::saveInlineTrackNumber(const QSqlDatabase& db, int id, int previous,
        int value, const QString& directory, bool enabled, const WriteTarget& target, QString* error) {
    return saveInlineField(db, id, QString::number(previous), QString::number(value),
            directory, enabled, target, error, QStringLiteral("tracknumber"));
}
QString mixxx::rekordbox::saveInlineReference(const QSqlDatabase& db,
        int id,
        ReferenceField field,
        const QString& previous,
        const QString& value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target,
        QString* error) {
    const auto column = field == ReferenceField::Artist ? QStringLiteral("artist")
            : field == ReferenceField::Album ? QStringLiteral("album") : QStringLiteral("genre");
    return saveInlineField(db, id, previous, value, directory, enabled, target, error, column);
}
QString mixxx::rekordbox::saveInlineTitle(const QSqlDatabase& db,
        int id,
        const QString& previous,
        const QString& value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target,
        QString* error) {
    return saveInlineField(db, id, previous, value, directory, enabled, target, error,
            QStringLiteral("title"));
}
void mixxx::rekordbox::openCommentLab(QWidget* parent, const QString& path, bool enabled) {
    if (!enabled || path.isEmpty()) {
        return;
    }
    const auto title = QObject::tr("Rekordbox comment lab");
    QFile source(path);
    if (!source.open(QIODevice::ReadOnly) || source.size() > 32 * 1024 * 1024) {
        QMessageBox::warning(parent, title, QObject::tr("Choose a readable PDB up to 32 MiB."));
        return;
    }
    const auto bytes = source.readAll();
    const auto rows = readComments(bytes);
    QStringList options;
    QList<quint32> ids;
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        if (it->offset >= 0) {
            options.append(QStringLiteral("#%1  %2").arg(it.key()).arg(it->title));
            ids.append(it.key());
        }
    }
    if (ids.isEmpty()) {
        QMessageBox::warning(parent, title, QObject::tr("No supported comments found."));
        return;
    }
    bool accepted = false;
    const auto choice = QInputDialog::getItem(parent, title,
            QObject::tr("Choose a track to edit in a new local copy."),
            options, 0, false, &accepted);
    if (!accepted || !options.contains(choice)) {
        return;
    }
    const auto id = ids.at(options.indexOf(choice));
    const auto original = rows.value(id).comment;
    const auto capacity = layoutFor(bytes, rows.value(id), id).capacity;
    const auto replacement = QInputDialog::getText(parent, title,
            capacity > 0
                    ? QObject::tr("Enter 1 to %1 printable ASCII characters for the copy.").arg(capacity)
                    : QObject::tr("Keep exactly %1 printable ASCII characters for this track.")
                              .arg(original.size()),
            QLineEdit::Normal, original, &accepted);
    if (!accepted || replacement == original) {
        return;
    }
    const auto edited = editComment(bytes, id, replacement, enabled);
    if (edited.isEmpty()) {
        QMessageBox::warning(parent, title, QObject::tr("Invalid comment or verification failed."));
        return;
    }
    const auto folder = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    QTemporaryFile copy(QDir(folder).filePath(QStringLiteral("mixxx-comments-XXXXXX.pdb")));
    if (folder.isEmpty() || !copy.open() || copy.write(edited) != edited.size() ||
            !copy.flush() || !copy.seek(0) || copy.readAll() != edited) {
        QMessageBox::warning(parent, title, QObject::tr("Could not verify the saved copy."));
        return;
    }
    copy.setAutoRemove(false);
    QMessageBox::information(parent, title, QObject::tr("Saved a separate test copy in %1.")
            .arg(copy.fileName()));
}
