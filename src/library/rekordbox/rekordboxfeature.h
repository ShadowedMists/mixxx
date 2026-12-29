// This feature reads tracks, playlists and folders from removable Recordbox
// prepared devices (USB drives, etc), by parsing the binary *.PDB files
// stored on each removable device. It does not read the locally stored
// Rekordbox database (Collection).

// It draws heavily from the hard work completed here:

//      https://github.com/Deep-Symmetry/crate-digger

// And uses the C++ Kaitai Struct binary parsing libraries:

//      http://kaitai.io
//      https://github.com/kaitai-io/kaitai_struct
//      https://github.com/kaitai-io/kaitai_struct_cpp_stl_runtime

// The *.PDB C++ files:

//      rekordbox_pdb.h
//      rekordbox_pdb.cpp

// Were generated from the following structure definition file:

//      https://github.com/Deep-Symmetry/crate-digger/blob/master/src/main/kaitai/rekordbox_pdb.ksy

#pragma once

#include <QFuture>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QQueue>
#include <QStringListModel>
#include <QtConcurrentRun>
#include <fstream>

#include "library/baseexternallibraryfeature.h"
#include "library/baseexternalplaylistmodel.h"
#include "library/baseexternaltrackmodel.h"
#include "library/rekordbox/commentlab.h"
#include "library/rekordbox/onelibrary.h"
#include "library/treeitemmodel.h"
#include "util/parented_ptr.h"

namespace mixxx::rekordbox {
struct WriteTarget;
struct OneLibraryPlaylist;
bool createDeviceTables(QSqlDatabase& database);
QString importDevice(QSqlDatabase& database, TreeItem* deviceItem);
}

class TrackCollectionManager;
class BaseExternalPlaylistModel;

class RekordboxPlaylistModel : public BaseExternalPlaylistModel {
    Q_OBJECT
  public:
    RekordboxPlaylistModel(QObject* parent,
            TrackCollectionManager* pTrackCollectionManager,
            QSharedPointer<BaseTrackCache> trackSource,
            UserSettingsPointer settings);
    Capabilities getCapabilities() const override;
    void reorderTracks(const QList<int>& rows, int before);
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;
    bool setData(const QModelIndex& index,
            const QVariant& value,
            int role = Qt::EditRole) override;
    TrackPointer getTrack(const QModelIndex& index) const override;
    bool isColumnHiddenByDefault(int column) override;
    bool isColumnInternal(int column) override;
    void addMembershipActions(QMenu* menu, const QModelIndexList& indices);

  protected:
    void initSortColumnMapping() override;
    QVariant rawValue(const QModelIndex& index) const override;

  private:
    friend class RekordboxFeature;
    friend class RekordboxModelTestAccess;
    struct PendingEdit {
        quint64 token;
        QVariant value;
    };
    quint64 addPendingEdit(TrackId id, int column, const QVariant& rawValue);
    void finishPendingEdit(TrackId id, int column, quint64 token);
    void notifyPendingEdit(TrackId id, int column);
    QMap<QPair<int, int>, QList<PendingEdit>> m_pendingEdits;
    quint64 m_nextEditToken = 0;
    const UserSettingsPointer m_commentSettings;
    const QSharedPointer<BaseTrackCache> m_commentCache;
};

class RekordboxFeature : public BaseExternalLibraryFeature {
    Q_OBJECT
  public:
    RekordboxFeature(Library* pLibrary, UserSettingsPointer pConfig);
    ~RekordboxFeature() override;

    bool dragMoveAcceptChild(const QModelIndex& index, const QList<QUrl>& urls) override;
    bool dropAcceptChild(const QModelIndex& index, const QList<QUrl>& urls, QObject* source) override;
    Qt::ItemFlags playlistFlags(const QModelIndex& index) const;
    bool movePlaylist(const QModelIndex& source, const QModelIndex& parent, int row, bool apply);
    QVariant title() override;
    static bool isSupported();
    void bindLibraryWidget(WLibrary* libraryWidget,
            KeyboardEventFilter* keyboard) override;

    TreeItemModel* sidebarModel() const override;

  public slots:
    void activate() override;
    void activateChild(const QModelIndex& index) override;
    void refreshLibraryModels();
    void onRekordboxDevicesFound();
    void onTracksFound();

  protected:
    void addChildContextActions(QMenu* menu, const QModelIndex& index) override;

  private slots:
    void htmlLinkClicked(const QUrl& link);

  private:
    friend class RekordboxPlaylistModel;
    enum class MetadataField { Comment, Rating, Artist, Album, Genre, Title, Year, TrackNumber };
    void queueMetadataEdit(MetadataField field, int localId, int column, quint64 token, const QString& previous,
            const QString& value, const QString& directory,
            const mixxx::rekordbox::WriteTarget& target);
    void reviewLegacyMetadata(const mixxx::rekordbox::WriteTarget& target);
    enum class PlaylistAction { Create, Rename, Delete, AddTracks, RemoveTracks, DropTracks, Reorder, Move };
    struct SelectedTrack {
        quint32 id;
        int position;
        QString location;
    };
    struct QueuedPlaylistEdit {
        PlaylistAction action;
        mixxx::rekordbox::WriteTarget target;
        mixxx::rekordbox::OneLibraryPlaylist expected;
        QVector<SelectedTrack> tracks;
        int before;
        quint32 destinationFolder;
        QString name;
    };
    void addMembershipActions(QMenu* menu, const QModelIndexList& indices);
    bool editingEnabled() const;
    QVector<SelectedTrack> selectedTracks(const QModelIndexList& indices) const;
    void editDevicePlaylist(PlaylistAction action,
            const mixxx::rekordbox::WriteTarget& target,
            const mixxx::rekordbox::OneLibraryPlaylist& expected,
            const QVector<SelectedTrack>& tracks = {}, int before = -1,
            quint32 destinationFolder = 0);
    void startPlaylistEdit(const QueuedPlaylistEdit& edit);
    void drainPlaylistQueue();
    void discardPlaylistQueue();
    void refreshDevice(const QString& path, quint32 playlistId = 0,
            quint32 parentId = 0, const QString& createdName = {});
    QString formatRootViewHtml() const;
    std::unique_ptr<BaseSqlTableModel> createPlaylistModelForPlaylist(
            const QVariant& data) override;

    parented_ptr<TreeItemModel> m_pSidebarModel;
    parented_ptr<RekordboxPlaylistModel> m_pRekordboxPlaylistModel;

    QFutureWatcher<QList<TreeItem*>> m_devicesFutureWatcher;
    QFuture<QList<TreeItem*>> m_devicesFuture;
    QFutureWatcher<QString> m_tracksFutureWatcher;
    QFuture<QString> m_tracksFuture;
    QThreadPool m_writePool;
    int m_pendingWrites = 0;
    bool m_playlistWritePending = false;
    QQueue<QueuedPlaylistEdit> m_playlistQueue;
    bool m_waitingForPlaylistRefresh = false;
    quint64 m_trackScanGeneration = 0;
    QString m_title;
    QString m_activeDevicePath;
    quint32 m_activePlaylistId = 0;
    quint32 m_activePlaylistParent = 0;
    QString m_activePlaylistName;

    QSharedPointer<BaseTrackCache> m_trackSource;
};
