#include "library/rekordbox/commentlab.h"
#ifdef MIXXX_REKORDBOX_ONELIBRARY
#include "library/rekordbox/onelibrary.h"
#endif

#include <algorithm>
#include <limits>
#include <QCryptographicHash>
#include <QSaveFile>
#include <QLockFile>
#include <QDateTime>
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
                                const auto name = artist
                                        ? decode(static_cast<Pdb::artist_row_t*>(row->body())->name())
                                        : album ? decode(static_cast<Pdb::album_row_t*>(row->body())->name())
                                                : decode(static_cast<Pdb::genre_row_t*>(row->body())->name());
                                if (names.contains(key)) {
                                    return {};
                                }
                                names.insert(key, name);
                                const auto offset = artist
                                        ? (static_cast<Pdb::artist_row_t*>(row->body())->subtype() == 0x64
                                                          ? static_cast<Pdb::artist_row_t*>(row->body())->ofs_name_far()
                                                          : static_cast<Pdb::artist_row_t*>(row->body())->ofs_name_near())
                                        : album ? static_cast<Pdb::album_row_t*>(row->body())->ofs_name() : 4;
                                const auto namePos = qsizetype(index) * 4096 + row->row_base() + offset;
                                if (namePos >= qsizetype(index) * 4096 + 40 &&
                                        namePos < qsizetype(index) * 4096 + 4060) {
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

namespace {
bool matchesFile(const QString& path, const QByteArray& expected) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) && file.size() == expected.size() &&
            file.readAll() == expected && file.error() == QFileDevice::NoError;
}

bool replaceVerifiedSource(const WriteTarget& target,
        const QByteArray& oldData, const QByteArray& newData) {
    if (!target.matchesDevice() || QFileInfo(target.path).isSymLink()) {
        return false;
    }
    QSaveFile file(target.path);
    file.setDirectWriteFallback(false);
    return file.open(QIODevice::WriteOnly) && file.write(newData) == newData.size() &&
            file.flush() && target.matchesDevice() && matchesFile(target.path, oldData) &&
            file.commit();
}

QString digest(const QByteArray& data) {
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}
}
}

namespace mixxx::rekordbox {
static QString saveInlineField(const QSqlDatabase& database,
        int localId,
        const QString& previous,
        const QString& value,
        const QString& directory,
        bool enabled,
        const WriteTarget& requestedTarget,
        QString* error,
        const QString& column) {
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
    QFile source(path);
    const bool oneLibrary = path.endsWith(QStringLiteral(".db"), Qt::CaseInsensitive);
    if (!source.open(QIODevice::ReadOnly) || source.size() > (oneLibrary ? 256 : 32) * 1024 * 1024) {
        return {};
    }
    const auto bytes = source.readAll();
    if (bytes.size() != source.size() || source.error() != QFileDevice::NoError) {
        return {};
    }
    source.close();
    bool matches = false;
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (oneLibrary) {
        const auto contents = readOneLibrary(bytes);
        for (const auto& track : contents.tracks) {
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
#ifdef MIXXX_REKORDBOX_ONELIBRARY
    if (oneLibrary) {
        edited = editOneLibrary(bytes, id, column, previous, value);
    } else
#endif
    if (numeric) {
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
            *error = QObject::tr("The local backup directory could not be created.");
        }
        return {};
    }
    if (direct) {
        const auto name = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")) +
                QStringLiteral("-") + digest(bytes) + QStringLiteral("-") + digest(edited) +
                (oneLibrary ? QStringLiteral("-XXXXXX.db") : QStringLiteral("-XXXXXX.pdb"));
        QTemporaryFile backup(QDir(directory).filePath(name));
        if (!backup.open() || backup.write(bytes) != bytes.size() || !backup.flush()) {
            return {};
        }
        const auto backupPath = backup.fileName();
        backup.close();
        if (!matchesFile(backupPath, bytes)) {
            return {};
        }
        backup.setAutoRemove(false);
        if (target.readyToWrite && !target.readyToWrite()) {
            if (error) {
                *error = QObject::tr("rekordbox opened during the save. No USB changes were made.");
            }
            return {};
        }
        if (!replaceVerifiedSource(target, bytes, edited)) {
            if (error) {
                *error = QObject::tr("USB replacement failed. Verify the device before retrying. Backup at %1").arg(backupPath);
            }
            return {};
        }
        query.prepare(QStringLiteral("UPDATE rekordbox_library SET %1 = ? WHERE id = ? AND %1 = ? AND pdb_path = ?").arg(column));
        query.addBindValue(numeric ? QVariant(value.toInt()) : QVariant(value));
        query.addBindValue(localId);
        query.addBindValue(numeric ? QVariant(previous.toInt()) : QVariant(previous));
        query.addBindValue(path);
        if (target.matchesDevice() && matchesFile(path, edited) &&
                query.exec() && query.numRowsAffected() == 1) {
            qInfo() << "Verified Rekordbox USB edit. Backup" << backupPath;
            return path;
        }
        const bool restored = target.matchesDevice() &&
                (matchesFile(path, bytes) ||
                        (replaceVerifiedSource(target, edited, bytes) && matchesFile(path, bytes)));
        if (error) {
            *error = restored ? QObject::tr("Save failed. The original database was restored.")
                              : QObject::tr("Could not verify rollback. Stop using this drive and recover from %1").arg(backupPath);
        }
        return {};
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
