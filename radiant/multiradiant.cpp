/*
   multiradiant - cooperative (networked) map editing for NetRadiant-Custom.

   This file is part of NetRadiant-Custom / GtkRadiant and is distributed
   under the same terms (GPL v2 or later). See the GPL file in the repo root.

   Model
   -----
   One Radiant hosts (listens on a TCP port), others join it directly.
   Every entity/brush/patch gets a session-wide id. After each local undoable
   operation the scene is diffed against a "shadow" copy of the last synced
   state; the differences (full .map text of each changed object) are sent to
   the host, which validates them (selection ownership, region claims, object
   versions), applies them and relays them to everybody else. The host is the
   single authority on ordering, so no merge logic is needed: a rejected
   change is answered with the authoritative state of that object.

   Undo/redo inside a session is per mapper: it replays the inverse of your
   own operations as new operations, and skips objects somebody else has
   changed since.
 */

#include "multiradiant.h"

#include "debugging/debugging.h"

#include "iundo.h"
#include "iscenegraph.h"
#include "ientity.h"
#include "ieclass.h"
#include "ibrush.h"
#include "ipatch.h"
#include "imap.h"
#include "iselection.h"
#include "irender.h"
#include "renderable.h"
#include "iscriplib.h"
#include "igl.h"

#include "scenelib.h"
#include "maplib.h"
#include "render.h"
#include "stream/stringstream.h"
#include "stream/memstream.h"
#include "stream/textfilestream.h"
#include "stringio.h"
#include "os/path.h"
#include "math/aabb.h"
#include "math/matrix.h"

#include "map.h"
#include "brush.h"
#include "brushnode.h"
#include "patch.h"
#include "mainframe.h"
#include "camwindow.h"
#include "select.h"
#include "commands.h"
#include "preferencesystem.h"
#include "referencecache.h"
#include "qe3.h"
#include "environment.h"
#include "sendbuilds.h"
#include "entity.h"
#include "gtkutil/menu.h"
#include "gtkmisc.h"
#include "signal/isignal.h"

#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkInterface>
#include <QDataStream>
#include <QTimer>
#include <QElapsedTimer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QSpinBox>
#include <QMessageBox>
#include <QMenuBar>
#include <QMenu>
#include <QCoreApplication>
#include <QtEndian>
#include <QPointer>
#include <QApplication>
#include <QGuiApplication>

#include <cmath>

#include <vector>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <memory>
#include <numeric>
#include <deque>

void Map_Rename( const char* filename ); // map.cpp; only the test script needs it

namespace
{

typedef quint64 NetId;

const quint32 c_protocol = 1;
const int c_defaultPort = 39100;

enum : quint8 { kEntity = 0, kBrush = 1, kPatch = 2 };
enum : quint8 { FLAG_MANUAL_TEXTURING = 1 };

enum MsgType : quint8
{
	mHello = 1,     // c->h
	mWelcome,       // h->c
	mReject,        // h->c
	mPeers,         // h->all
	mSnapshot,      // h->c
	mOp,            // c->h: local operation; h->c: relayed operation
	mAck,           // h->c
	mCorrect,       // h->c: authoritative state for rejected records
	mSel,           // c->h: my selection (lock request)
	mLocks,         // h->all: locks of one peer
	mDeny,          // h->c: lock request denied for these ids
	mPresence,      // c->h, h->all: camera + selection boxes
	mClaimReq,      // c->h
	mClaims,        // h->all: all claims
	mFlagReq,       // c->h
	mFlags,         // h->all
	mCheck,         // h->c: state checksum
	mCheckOk,       // c->h
	mSynced,        // h->c: everybody agreed on state N
	mResyncReq,     // c->h
	mPing,
	mPong,
};

struct Box
{
	bool valid = false;
	float mn[3] = { 0, 0, 0 };
	float mx[3] = { 0, 0, 0 };
};

inline Box box_from_aabb( const AABB& aabb ){
	Box b;
	if ( aabb.extents[0] < 0 || aabb.extents[1] < 0 || aabb.extents[2] < 0 ) {
		return b;
	}
	b.valid = true;
	for ( int i = 0; i < 3; ++i )
	{
		b.mn[i] = aabb.origin[i] - aabb.extents[i];
		b.mx[i] = aabb.origin[i] + aabb.extents[i];
	}
	return b;
}

/// true if the boxes overlap by more than a hair (touching faces do not count)
inline bool box_intersects( const Box& a, const Box& b ){
	if ( !a.valid || !b.valid ) {
		return false;
	}
	const float eps = 0.01f;
	for ( int i = 0; i < 3; ++i )
	{
		if ( a.mx[i] <= b.mn[i] + eps || b.mx[i] <= a.mn[i] + eps ) {
			return false;
		}
	}
	return true;
}

inline bool box_equal( const Box& a, const Box& b ){
	if ( a.valid != b.valid ) {
		return false;
	}
	for ( int i = 0; i < 3; ++i )
	{
		if ( a.mn[i] != b.mn[i] || a.mx[i] != b.mx[i] ) {
			return false;
		}
	}
	return true;
}

struct State
{
	bool exists = false;
	quint8 kind = kEntity;
	NetId parent = 0;
	QByteArray text;

	bool operator==( const State& other ) const {
		if ( exists != other.exists ) {
			return false;
		}
		return !exists || ( kind == other.kind && parent == other.parent && text == other.text );
	}
};

struct Rec
{
	NetId id = 0;
	State st;
	quint32 version = 0; // c->h: base version the change was made against; h->c: new version
	quint8 flags = 0;
	Box box;
};

QDataStream& operator<<( QDataStream& s, const Box& b ){
	s << b.valid;
	if ( b.valid ) {
		for ( int i = 0; i < 3; ++i ) s << b.mn[i];
		for ( int i = 0; i < 3; ++i ) s << b.mx[i];
	}
	return s;
}
QDataStream& operator>>( QDataStream& s, Box& b ){
	s >> b.valid;
	if ( b.valid ) {
		for ( int i = 0; i < 3; ++i ) s >> b.mn[i];
		for ( int i = 0; i < 3; ++i ) s >> b.mx[i];
	}
	return s;
}
QDataStream& operator<<( QDataStream& s, const Rec& r ){
	s << r.id << r.st.exists << r.version;
	if ( r.st.exists ) {
		s << r.st.kind << r.st.parent << r.st.text << r.flags;
	}
	s << r.box;
	return s;
}
QDataStream& operator>>( QDataStream& s, Rec& r ){
	s >> r.id >> r.st.exists >> r.version;
	if ( r.st.exists ) {
		s >> r.st.kind >> r.st.parent >> r.st.text >> r.flags;
	}
	s >> r.box;
	return s;
}

template<typename T>
QDataStream& operator<<( QDataStream& s, const std::vector<T>& v ){
	s << quint32( v.size() );
	for ( const T& t : v ) s << t;
	return s;
}
template<typename T>
QDataStream& operator>>( QDataStream& s, std::vector<T>& v ){
	quint32 n;
	s >> n;
	v.clear();
	for ( quint32 i = 0; i < n && s.status() == QDataStream::Ok; ++i )
	{
		T t;
		s >> t;
		v.push_back( t );
	}
	return s;
}

/// outgoing message builder
struct Out
{
	QByteArray data;
	QDataStream s;
	Out() : s( &data, QIODevice::WriteOnly ){
		s.setVersion( QDataStream::Qt_5_12 );
		s.setFloatingPointPrecision( QDataStream::SinglePrecision );
	}
};
inline void in_init( QDataStream& s ){
	s.setVersion( QDataStream::Qt_5_12 );
	s.setFloatingPointPrecision( QDataStream::SinglePrecision );
}

inline quint64 fnv1a( const char* data, std::size_t size, quint64 h = 14695981039346656037ull ){
	for ( std::size_t i = 0; i < size; ++i )
	{
		h ^= static_cast<unsigned char>( data[i] );
		h *= 1099511628211ull;
	}
	return h;
}
inline quint64 mix64( quint64 x ){
	x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
	x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
	x ^= x >> 33;
	return x;
}
inline quint64 state_hash( NetId id, const State& st ){
	if ( !st.exists ) {
		return 0;
	}
	quint64 h = fnv1a( st.text.constData(), st.text.size() );
	h = mix64( h ^ mix64( id ) ^ mix64( st.parent * 31 + st.kind + 1 ) );
	return h == 0 ? 1 : h;
}

// ---------------------------------------------------------------- scene helpers

template<typename Functor>
class ChildWalker final : public scene::Traversable::Walker
{
	Functor& m_functor;
public:
	ChildWalker( Functor& functor ) : m_functor( functor ){
	}
	bool pre( scene::Node& node ) const override {
		m_functor( node );
		return false;
	}
};
template<typename Functor>
inline void forEachChild( scene::Node& node, Functor functor ){
	if ( scene::Traversable* traversable = Node_getTraversable( node ) ) {
		traversable->traverse( ChildWalker<Functor>( functor ) );
	}
}

inline bool isChildOf( scene::Node& parent, scene::Node& child ){
	bool found = false;
	forEachChild( parent, [&]( scene::Node& node ){
		if ( &node == &child ) {
			found = true;
		}
	} );
	return found;
}

inline Box nodeBox( scene::Node& node ){
	class BoxVisitor final : public scene::Instantiable::Visitor
	{
	public:
		mutable Box m_box;
		void visit( scene::Instance& instance ) const override {
			if ( !m_box.valid ) {
				m_box = box_from_aabb( instance.worldAABB() );
			}
		}
	} visitor;
	if ( scene::Instantiable* instantiable = Node_getInstantiable( node ) ) {
		instantiable->forEachInstance( visitor );
	}
	return visitor.m_box;
}

inline void nodeSetSelected( scene::Node& node, bool selected ){
	class SelectVisitor final : public scene::Instantiable::Visitor
	{
		bool m_selected;
	public:
		SelectVisitor( bool selected ) : m_selected( selected ){
		}
		void visit( scene::Instance& instance ) const override {
			Instance_setSelected( instance, m_selected );
		}
	} visitor( selected );
	if ( scene::Instantiable* instantiable = Node_getInstantiable( node ) ) {
		instantiable->forEachInstance( visitor );
	}
}

typedef std::vector<std::pair<QByteArray, QByteArray>> KeyValues;

inline QByteArray entityText( const Entity& entity ){
	class Collect final : public Entity::Visitor
	{
	public:
		KeyValues m_kv;
		void visit( const char* key, const char* value ) override {
			m_kv.emplace_back( QByteArray( key ), QByteArray( value ) );
		}
	} collect;
	entity.forEachKeyValue( collect );
	std::sort( collect.m_kv.begin(), collect.m_kv.end() );
	QByteArray out;
	QDataStream s( &out, QIODevice::WriteOnly );
	s.setVersion( QDataStream::Qt_5_12 );
	s << quint8( entity.isContainer() ? 1 : 0 ) << quint32( collect.m_kv.size() );
	for ( const auto& [key, value] : collect.m_kv ) s << key << value;
	return out;
}

inline bool entityText_parse( const QByteArray& text, bool& container, KeyValues& kv ){
	QDataStream s( text );
	s.setVersion( QDataStream::Qt_5_12 );
	quint8 c;
	quint32 n;
	s >> c >> n;
	container = c != 0;
	kv.clear();
	for ( quint32 i = 0; i < n && s.status() == QDataStream::Ok; ++i )
	{
		QByteArray key, value;
		s >> key >> value;
		kv.emplace_back( key, value );
	}
	return s.status() == QDataStream::Ok;
}

inline const char* keyvalues_classname( const KeyValues& kv ){
	for ( const auto& [key, value] : kv )
	{
		if ( key == "classname" ) {
			return value.constData();
		}
	}
	return "";
}

inline QByteArray exportPrimitive( scene::Node& node ){
	MapExporter* exporter = NodeTypeCast<MapExporter>::cast( node );
	if ( exporter == 0 ) {
		return QByteArray();
	}
	BufferOutputStream out;
	TokenWriter& writer = GlobalScripLibModule::getTable().m_pfnNewSimpleTokenWriter( out );
	exporter->exportTokens( writer );
	writer.release();
	return QByteArray( out.data(), static_cast<int>( out.size() ) );
}

/// copies geometry + texturing of \p src into the live node \p dst. false = different kinds.
inline bool copyPrimitive( scene::Node& dst, scene::Node& src ){
	if ( Brush* d = Node_getBrush( dst ) ) {
		Brush* s = Node_getBrush( src );
		if ( s == 0 ) {
			return false;
		}
		d->clear();
		d->copy( *s );
		return true;
	}
	if ( Patch* d = Node_getPatch( dst ) ) {
		Patch* s = Node_getPatch( src );
		if ( s == 0 ) {
			return false;
		}
		UndoMemento* memento = s->exportState();
		d->importState( memento );
		memento->release();
		return true;
	}
	return false;
}

inline QString timestamp(){
	return QDateTime::currentDateTime().toString( "yyyyMMdd_HHmmss" );
}

// ---------------------------------------------------------------- preferences

CopiedString g_mrName( "mapper" );
CopiedString g_mrLastAddress( "" );
int g_mrPort = c_defaultPort;
int g_mrAutosaveSeconds = 30;
int g_mrAutosaveKeep = 30;

// ---------------------------------------------------------------- session

struct Shadow
{
	State st;                // last synced state (canonical/wire text)
	QByteArray localText;    // what this Radiant exports for that state (primitives)
	quint32 version = 0;
	quint8 flags = 0;
	Box box;
	scene::Node* node = 0;   // IncRef'd
	bool attached = false;   // node is linked under its parent (as of last scan/apply)
	NetId sceneParent = 0;   // parent the node is actually linked under
	quint32 epoch = 0;
	quint64 hash = 0;
};

struct Change
{
	NetId id = 0;
	scene::Node* node = 0;
	State after;
	QByteArray localText;
	Box box;
	bool isNew = false;
};

struct Target
{
	NetId id = 0;
	State st;
	quint32 version = 0;
	bool force = false;
	bool setFlags = false;
	quint8 flags = 0;
};

struct UndoItem
{
	NetId id;
	State before;
	State after;
};
typedef std::vector<UndoItem> UndoEntry;

struct Claim
{
	quint32 id = 0;
	quint32 owner = 0;
	Box box;
};
QDataStream& operator<<( QDataStream& s, const Claim& c ){
	return s << c.id << c.owner << c.box;
}
QDataStream& operator>>( QDataStream& s, Claim& c ){
	return s >> c.id >> c.owner >> c.box;
}

struct PeerInfo
{
	QString name;
	bool hasCamera = false;
	float camOrigin[3] = { 0, 0, 0 };
	float camAngles[3] = { 0, 0, 0 };
	std::vector<Box> boxes;
};

/// host side connection
struct Peer
{
	QTcpSocket* sock = 0;
	QByteArray buf;
	quint32 id = 0; // 0 until hello accepted
	bool dead = false;
	bool checkOk = false;
	QElapsedTimer lastSeen;
};

const unsigned char c_peerColours[][3] = {
	{ 255, 170, 0 }, { 0, 200, 255 }, { 255, 80, 200 }, { 120, 255, 80 },
	{ 255, 255, 80 }, { 160, 120, 255 }, { 255, 110, 90 }, { 80, 255, 200 },
};
inline Colour4b peerColour( quint32 peer, int scale = 255 ){
	const unsigned char* c = c_peerColours[peer % ( sizeof( c_peerColours ) / sizeof( c_peerColours[0] ) )];
	return Colour4b( static_cast<unsigned char>( c[0] * scale / 255 ), static_cast<unsigned char>( c[1] * scale / 255 ), static_cast<unsigned char>( c[2] * scale / 255 ), 255 );
}

class Session;
Session* g_session = 0;

class PeerRenderer final : public Renderable, public OpenGLRenderable
{
	mutable std::vector<PointVertex> m_lines;
public:
	Shader* m_shader = 0;
	bool m_attached = false;

	void addLine( const Vector3& a, const Vector3& b, const Colour4b& colour ) const {
		m_lines.push_back( PointVertex( Vertex3f( a[0], a[1], a[2] ), colour ) );
		m_lines.push_back( PointVertex( Vertex3f( b[0], b[1], b[2] ), colour ) );
	}
	void addBox( const Box& box, const Colour4b& colour, float grow ) const {
		if ( !box.valid ) {
			return;
		}
		const Vector3 mn( box.mn[0] - grow, box.mn[1] - grow, box.mn[2] - grow );
		const Vector3 mx( box.mx[0] + grow, box.mx[1] + grow, box.mx[2] + grow );
		const Vector3 c[8] = {
			Vector3( mn[0], mn[1], mn[2] ), Vector3( mx[0], mn[1], mn[2] ), Vector3( mx[0], mx[1], mn[2] ), Vector3( mn[0], mx[1], mn[2] ),
			Vector3( mn[0], mn[1], mx[2] ), Vector3( mx[0], mn[1], mx[2] ), Vector3( mx[0], mx[1], mx[2] ), Vector3( mn[0], mx[1], mx[2] ),
		};
		for ( int i = 0; i < 4; ++i )
		{
			addLine( c[i], c[( i + 1 ) % 4], colour );
			addLine( c[i + 4], c[( i + 1 ) % 4 + 4], colour );
			addLine( c[i], c[i + 4], colour );
		}
	}
	void build() const;

	void render( RenderStateFlags state ) const override {
		if ( m_lines.empty() ) {
			return;
		}
		gl().glColorPointer( 4, GL_UNSIGNED_BYTE, sizeof( PointVertex ), &m_lines.front().colour );
		gl().glVertexPointer( 3, GL_FLOAT, sizeof( PointVertex ), &m_lines.front().vertex );
		gl().glDrawArrays( GL_LINES, 0, static_cast<GLsizei>( m_lines.size() ) );
	}
	void renderSolid( Renderer& renderer, const VolumeTest& volume ) const override {
		if ( m_shader == 0 || !MultiRadiant_active() ) {
			return;
		}
		build();
		if ( m_lines.empty() ) {
			return;
		}
		renderer.SetState( m_shader, Renderer::eWireframeOnly );
		renderer.SetState( m_shader, Renderer::eFullMaterials );
		renderer.addRenderable( *this, g_matrix4_identity );
	}
	void renderWireframe( Renderer& renderer, const VolumeTest& volume ) const override {
		renderSolid( renderer, volume );
	}
};

class Session
{
public:
	enum Role { eNone, eHost, eClient };

	Role m_role = eNone;
	QObject m_ctx;
	QTimer m_flushTimer;
	QTimer m_selTimer;
	QTimer m_tick;
	QElapsedTimer m_clock;

	// identity
	quint32 m_myId = 0;
	quint64 m_idCounter = 0;
	QString m_password;
	QString m_hostMapName;

	// scene mirror
	std::unordered_map<NetId, Shadow> m_shadow;
	std::unordered_map<scene::Node*, NetId> m_idOf;
	std::unordered_set<Undoable*> m_dirty;
	bool m_touched = false;      // something changed since the last scan
	bool m_fullScan = false;     // next scan re-exports everything
	quint32 m_epoch = 0;
	quint64 m_hash = 0;
	quint32 m_count = 0;
	int m_applying = 0;
	int m_opDepth = 0;
	qint64 m_opSince = 0;
	bool m_selfMapChange = false;
	QByteArray m_commands;       // names of operations finished since the last flush

	// ownership
	std::map<quint32, std::unordered_set<NetId>> m_locks;
	std::vector<Claim> m_claims;
	quint32 m_nextClaimId = 1;
	std::map<quint32, PeerInfo> m_peers; // everybody except me
	std::unordered_set<NetId> m_sentSelection;

	// undo
	std::vector<UndoEntry> m_undo;
	std::vector<UndoEntry> m_redo;

	// host
	QTcpServer* m_server = 0;
	std::vector<std::unique_ptr<Peer>> m_conns;
	quint32 m_nextPeerId = 2;
	quint32 m_seq = 0;            // number of state changes broadcast
	quint32 m_agreedSeq = ~0u;
	quint32 m_checkSeq = ~0u;
	std::vector<Rec> m_agreedSnapshot;
	bool m_haveAgreed = false;

	// client
	QTcpSocket* m_sock = 0;
	QByteArray m_buf;
	bool m_awaitingSnapshot = false;
	bool m_joined = false;
	quint32 m_opNo = 0;
	std::map<quint32, std::vector<NetId>> m_pendingOps;
	std::unordered_map<NetId, int> m_pending;
	std::unordered_map<NetId, Rec> m_stash;
	QElapsedTimer m_lastHeard;

	// housekeeping
	bool m_changedSinceAutosave = false;
	qint64 m_lastAutosave = 0;
	qint64 m_lastCheck = 0;
	qint64 m_lastPing = 0;
	qint64 m_lastScanFallback = 0;
	qint64 m_lastSyncedSave = 0;
	bool m_syncedPending = false;
	quint32 m_syncedSeq = 0;
	bool m_forceSyncedSave = false;
	QByteArray m_lastPresence;
	PeerRenderer m_renderer;
	int m_blockedNotice = 0;

	Session(){
		m_clock.start();
		m_flushTimer.setSingleShot( true );
		m_flushTimer.setInterval( 0 );
		QObject::connect( &m_flushTimer, &QTimer::timeout, &m_ctx, [this](){ flushLocal(); } );
		m_selTimer.setSingleShot( true );
		m_selTimer.setInterval( 40 );
		QObject::connect( &m_selTimer, &QTimer::timeout, &m_ctx, [this](){ syncSelection(); } );
		m_tick.setInterval( 100 );
		QObject::connect( &m_tick, &QTimer::timeout, &m_ctx, [this](){ tick(); } );
		if ( lagMs() > 0 ) {
			QTimer* lagTimer = new QTimer( &m_ctx );
			lagTimer->setInterval( 5 );
			QObject::connect( lagTimer, &QTimer::timeout, &m_ctx, [](){ pumpDelayed(); } );
			lagTimer->start();
		}
	}

	bool active() const {
		return m_role != eNone;
	}
	bool sceneReady() const {
		return Map_Valid( g_map );
	}

	// ------------------------------------------------------------ logging

	void log( const QString& text ){
		globalOutputStream() << "[multiradiant] " << text.toUtf8().constData() << '\n';
	}
	void status( const QString& text ){
		log( text );
		Sys_Status( ( QString( "MultiRadiant: " ) + text ).toUtf8().constData() );
	}
	QString peerName( quint32 id ) const {
		if ( id == m_myId ) {
			return QString( g_mrName.c_str() );
		}
		const auto it = m_peers.find( id );
		return it != m_peers.end() ? it->second.name : QString( "peer %1" ).arg( id );
	}

	// ------------------------------------------------------------ shadow bookkeeping

	NetId allocId(){
		return ( NetId( m_myId ) << 40 ) | ++m_idCounter;
	}
	Shadow* find( NetId id ){
		const auto it = m_shadow.find( id );
		return it != m_shadow.end() ? &it->second : 0;
	}
	Shadow* findByNode( scene::Node* node, NetId* id = 0 ){
		const auto it = m_idOf.find( node );
		if ( it == m_idOf.end() ) {
			return 0;
		}
		if ( id != 0 ) {
			*id = it->second;
		}
		return find( it->second );
	}
	scene::Node* nodeOf( NetId id ){
		if ( id == 0 ) {
			return &GlobalSceneGraph().root();
		}
		Shadow* s = find( id );
		return s != 0 ? s->node : 0;
	}
	void setNode( Shadow& s, NetId id, scene::Node* node ){
		if ( s.node == node ) {
			return;
		}
		if ( s.node != 0 ) {
			m_idOf.erase( s.node );
			s.node->DecRef();
		}
		s.node = node;
		if ( node != 0 ) {
			node->IncRef();
			m_idOf[node] = id;
		}
	}
	void commit( NetId id, Shadow& s, const State& st, quint32 version, const Box& box ){
		if ( s.st.exists ) {
			m_hash ^= s.hash;
		}
		else
		{
			++m_count;
		}
		s.st = st;
		s.hash = state_hash( id, st );
		m_hash ^= s.hash;
		s.version = version;
		s.box = box;
	}
	void eraseShadow( NetId id ){
		const auto it = m_shadow.find( id );
		if ( it == m_shadow.end() ) {
			return;
		}
		Shadow& s = it->second;
		if ( s.st.exists ) {
			m_hash ^= s.hash;
			--m_count;
		}
		if ( s.node != 0 ) {
			m_idOf.erase( s.node );
			s.node->DecRef();
		}
		m_shadow.erase( it );
	}
	void clearShadows(){
		for ( auto& [id, s] : m_shadow )
		{
			if ( s.node != 0 ) {
				s.node->DecRef();
			}
		}
		m_shadow.clear();
		m_idOf.clear();
		m_dirty.clear();
		m_hash = 0;
		m_count = 0;
	}
	void clearState(){
		clearShadows();
		m_locks.clear();
		m_claims.clear();
		m_peers.clear();
		m_sentSelection.clear();
		m_undo.clear();
		m_redo.clear();
		m_pendingOps.clear();
		m_pending.clear();
		m_stash.clear();
		m_commands.clear();
		m_seq = 0;
		m_agreedSeq = ~0u;
		m_checkSeq = ~0u;
		m_agreedSnapshot.clear();
		m_haveAgreed = false;
		m_awaitingSnapshot = false;
		m_joined = false;
		m_opNo = 0;
		m_touched = false;
		m_fullScan = false;
		m_lastPresence.clear();
		m_syncedPending = false;
		m_lastSyncedSave = 0;
		m_forceSyncedSave = false;
	}

	// ------------------------------------------------------------ ownership queries

	quint32 lockOwner( NetId id ) const {
		for ( const auto& [peer, ids] : m_locks )
		{
			if ( ids.find( id ) != ids.end() ) {
				return peer;
			}
		}
		return 0;
	}
	/// returns the owner of a claim of somebody other than \p actor that \p box intrudes into, or 0
	quint32 foreignClaim( quint32 actor, const Box& box ) const {
		for ( const Claim& claim : m_claims )
		{
			if ( claim.owner != actor && box_intersects( claim.box, box ) ) {
				return claim.owner;
			}
		}
		return 0;
	}
	/// may \p actor change object \p id from \p before to \p after?
	bool allowed( quint32 actor, NetId id, const Shadow* before, const State& after, const Box& afterBox, quint32* blocker ){
		const quint32 owner = lockOwner( id );
		if ( owner != 0 && owner != actor ) {
			*blocker = owner;
			return false;
		}
		const quint8 kind = after.exists ? after.kind : ( before != 0 ? before->st.kind : quint8( kEntity ) );
		const bool isGroupEntity = kind == kEntity
		                           && entityIsContainer( after.exists ? after.text : ( before != 0 ? before->st.text : QByteArray() ) );
		if ( !isGroupEntity ) {
			quint32 claimOwner = 0;
			if ( before != 0 && before->st.exists ) {
				claimOwner = foreignClaim( actor, before->box );
			}
			if ( claimOwner == 0 && after.exists ) {
				claimOwner = foreignClaim( actor, afterBox );
			}
			if ( claimOwner != 0 ) {
				*blocker = claimOwner;
				return false;
			}
		}
		return true;
	}
	static bool entityIsContainer( const QByteArray& text ){
		return !text.isEmpty() && text.at( 0 ) != 0;
	}

	// ------------------------------------------------------------ scene scan (local diff)

	bool primitiveDirty( scene::Node& node, quint8 kind ) const {
		if ( m_dirty.empty() ) {
			return false;
		}
		if ( kind == kBrush ) {
			Brush* brush = Node_getBrush( node );
			if ( brush == 0 ) {
				return false;
			}
			if ( m_dirty.find( static_cast<Undoable*>( brush ) ) != m_dirty.end() ) {
				return true;
			}
			for ( Brush::const_iterator i = brush->begin(); i != brush->end(); ++i )
			{
				if ( m_dirty.find( static_cast<Undoable*>( ( *i ).get() ) ) != m_dirty.end() ) {
					return true;
				}
			}
			return false;
		}
		Patch* patch = Node_getPatch( node );
		return patch != 0 && m_dirty.find( static_cast<Undoable*>( patch ) ) != m_dirty.end();
	}

	void scan( bool full, std::vector<Change>& out ){
		++m_epoch;
		scene::Node& root = GlobalSceneGraph().root();
		std::vector<scene::Node*> entities;
		forEachChild( root, [&]( scene::Node& node ){
			if ( Node_getEntity( node ) != 0 ) {
				entities.push_back( &node );
			}
		} );
		for ( scene::Node* entityNode : entities )
		{
			Entity* entity = Node_getEntity( *entityNode );
			NetId eid = 0;
			Shadow* es = findByNode( entityNode, &eid );
			const QByteArray etext = entityText( *entity );
			if ( es == 0 ) {
				eid = allocId();
				Change change;
				change.id = eid;
				change.node = entityNode;
				change.after.exists = true;
				change.after.kind = kEntity;
				change.after.text = etext;
				change.box = nodeBox( *entityNode );
				change.isNew = true;
				out.push_back( change );
			}
			else
			{
				es->epoch = m_epoch;
				es->attached = true;
				es->sceneParent = 0;
				if ( etext != es->st.text ) {
					Change change;
					change.id = eid;
					change.node = entityNode;
					change.after.exists = true;
					change.after.kind = kEntity;
					change.after.text = etext;
					change.box = nodeBox( *entityNode );
					out.push_back( change );
				}
			}
			if ( !entity->isContainer() ) {
				continue;
			}
			forEachChild( *entityNode, [&]( scene::Node& child ){
				const quint8 kind = Node_isBrush( child ) ? kBrush : Node_isPatch( child ) ? kPatch : 255;
				if ( kind == 255 ) {
					return;
				}
				NetId cid = 0;
				Shadow* cs = findByNode( &child, &cid );
				if ( cs == 0 ) {
					Change change;
					change.id = allocId();
					change.node = &child;
					change.after.exists = true;
					change.after.kind = kind;
					change.after.parent = eid;
					change.after.text = exportPrimitive( child );
					change.localText = change.after.text;
					change.box = nodeBox( child );
					change.isNew = true;
					out.push_back( change );
				}
				else
				{
					cs->epoch = m_epoch;
					const bool moved = cs->st.parent != eid;
					cs->attached = true;
					cs->sceneParent = eid;
					if ( full || moved || primitiveDirty( child, kind ) ) {
						const QByteArray text = exportPrimitive( child );
						if ( moved || text != cs->localText ) {
							Change change;
							change.id = cid;
							change.node = &child;
							change.after.exists = true;
							change.after.kind = kind;
							change.after.parent = eid;
							change.after.text = text;
							change.localText = text;
							change.box = nodeBox( child );
							out.push_back( change );
						}
					}
				}
			} );
		}
		for ( auto& [id, s] : m_shadow )
		{
			if ( s.epoch != m_epoch ) {
				s.attached = false;
				Change change;
				change.id = id;
				change.node = s.node;
				change.box = s.box;
				out.push_back( change );
			}
		}
		m_dirty.clear();
		m_touched = false;
	}

	/// adopt the current scene as the session state (host start / host loaded another map)
	void rebuildFromScene(){
		clearShadows();
		std::vector<Change> changes;
		scan( true, changes );
		for ( const Change& change : changes )
		{
			if ( !change.after.exists ) {
				continue;
			}
			Shadow& s = m_shadow[change.id];
			setNode( s, change.id, change.node );
			s.attached = true;
			s.sceneParent = change.after.parent;
			s.localText = change.localText;
			s.epoch = m_epoch;
			commit( change.id, s, change.after, 1, change.box );
		}
	}

	// ------------------------------------------------------------ applying states to the scene

	void parsePrimitives( const std::vector<const QByteArray*>& texts, std::vector<scene::Node*>& out ){
		out.assign( texts.size(), 0 );
		if ( texts.empty() ) {
			return;
		}
		const MapFormat& format = Map_getFormat( g_map );
		const auto parseRange = [&]( std::size_t begin, std::size_t end ) -> bool {
			QByteArray buffer( "{\n\"classname\" \"func_group\"\n" );
			for ( std::size_t i = begin; i < end; ++i )
			{
				buffer += *texts[i];
				buffer += '\n';
			}
			buffer += "}\n";
			NodeSmartReference tmp( NewMapRoot( "" ) );
			const EBrushType brushType = GlobalBrushCreator().getFormat();
			BufferInputStream in( buffer.constData(), buffer.size() );
			format.readGraph( tmp, in, GlobalEntityCreator() );
			if ( GlobalBrushCreator().getFormat() != brushType ) {
				GlobalBrushCreator().toggleFormat( brushType );
				globalErrorStream() << "[multiradiant] received primitives in a different brush format; all mappers must use the same one\n";
				return false;
			}
			scene::Node* group = 0;
			forEachChild( tmp.get(), [&]( scene::Node& node ){
				if ( group == 0 ) {
					group = &node;
				}
			} );
			if ( group == 0 ) {
				return false;
			}
			std::vector<scene::Node*> kids;
			forEachChild( *group, [&]( scene::Node& node ){
				kids.push_back( &node );
			} );
			if ( kids.size() != end - begin ) {
				return false;
			}
			for ( std::size_t i = 0; i < kids.size(); ++i )
			{
				kids[i]->IncRef();
				out[begin + i] = kids[i];
			}
			return true;
		};
		if ( !parseRange( 0, texts.size() ) && texts.size() > 1 ) {
			for ( std::size_t i = 0; i < texts.size(); ++i )
			{
				if ( !parseRange( i, i + 1 ) ) {
					globalErrorStream() << "[multiradiant] could not parse a received primitive, skipped\n";
				}
			}
		}
	}

	scene::Node* createEntityNode( bool container, const KeyValues& kv ){
		EntityClass* eclass = GlobalEntityClassManager().findOrInsert( keyvalues_classname( kv ), container );
		scene::Node& node = GlobalEntityCreator().createEntity( eclass );
		node.IncRef();
		Entity* entity = Node_getEntity( node );
		for ( const auto& [key, value] : kv )
		{
			entity->setKeyValue( key.constData(), value.constData() );
		}
		node.m_layer = entity->isContainer() ? nullptr : GlobalSceneGraph().currentLayer();
		return &node; // caller owns one reference
	}

	bool applyDelete( NetId id, Shadow* s ){
		if ( s == 0 ) {
			return true;
		}
		scene::Node* node = s->node;
		if ( node != 0 ) {
			scene::Node* parent = s->st.kind == kEntity ? &GlobalSceneGraph().root() : nodeOf( s->sceneParent );
			if ( parent != 0 && isChildOf( *parent, *node ) ) {
				Node_getTraversable( *parent )->erase( *node );
			}
			if ( s->st.kind == kEntity ) {
				std::vector<NetId> kids;
				forEachChild( *node, [&]( scene::Node& child ){
					const auto it = m_idOf.find( &child );
					if ( it != m_idOf.end() ) {
						kids.push_back( it->second );
					}
				} );
				for ( NetId kid : kids ) eraseShadow( kid );
			}
		}
		eraseShadow( id );
		return true;
	}

	bool applyEntity( const Target& t, Shadow* s ){
		bool container;
		KeyValues kv;
		if ( !entityText_parse( t.st.text, container, kv ) ) {
			return false;
		}
		scene::Node& root = GlobalSceneGraph().root();
		scene::Traversable* rootTraversable = Node_getTraversable( root );
		if ( s != 0 && s->node != 0 ) {
			Entity* entity = Node_getEntity( *s->node );
			if ( entity == 0 ) {
				return false;
			}
			if ( !string_equal( entity->getClassName(), keyvalues_classname( kv ) ) ) {
				// classname changed: Radiant needs a new node for that; move the children over
				scene::Node* fresh = createEntityNode( container, kv );
				scene::Node* old = s->node;
				old->IncRef();
				std::vector<scene::Node*> kids;
				forEachChild( *old, [&]( scene::Node& child ){
					kids.push_back( &child );
				} );
				scene::Traversable* freshTraversable = Node_getTraversable( *fresh );
				for ( scene::Node* kid : kids )
				{
					kid->IncRef();
					Node_getTraversable( *old )->erase( *kid );
					if ( freshTraversable != 0 && Node_getEntity( *fresh )->isContainer() ) {
						freshTraversable->insert( *kid );
					}
					kid->DecRef();
				}
				if ( isChildOf( root, *old ) ) {
					rootTraversable->erase( *old );
				}
				rootTraversable->insert( *fresh );
				setNode( *s, t.id, fresh );
				fresh->DecRef();
				old->DecRef();
			}
			else
			{
				KeyValues current;
				bool dummy;
				entityText_parse( entityText( *entity ), dummy, current );
				for ( const auto& [key, value] : current )
				{
					const bool keep = std::any_of( kv.begin(), kv.end(), [&]( const std::pair<QByteArray, QByteArray>& p ){ return p.first == key; } );
					if ( !keep ) {
						entity->setKeyValue( key.constData(), "" );
					}
				}
				for ( const auto& [key, value] : kv )
				{
					if ( !string_equal( entity->getKeyValue( key.constData() ), value.constData() ) || !entity->hasKeyValue( key.constData() ) ) {
						entity->setKeyValue( key.constData(), value.constData() );
					}
				}
				if ( !s->attached && !isChildOf( root, *s->node ) ) {
					rootTraversable->insert( *s->node );
				}
			}
		}
		else
		{
			scene::Node* fresh = createEntityNode( container, kv );
			rootTraversable->insert( *fresh );
			s = &m_shadow[t.id];
			setNode( *s, t.id, fresh );
			fresh->DecRef();
		}
		s->attached = true;
		s->sceneParent = 0;
		s->localText.clear();
		commit( t.id, *s, t.st, t.version, nodeBox( *s->node ) );
		return true;
	}

	bool applyPrimitive( const Target& t, Shadow* s, scene::Node* parsed, bool wantedParse ){
		Shadow* ps = find( t.st.parent );
		if ( ps == 0 || ps->node == 0 || ps->st.kind != kEntity ) {
			return false;
		}
		Entity* parentEntity = Node_getEntity( *ps->node );
		scene::Traversable* parentTraversable = Node_getTraversable( *ps->node );
		if ( parentEntity == 0 || parentTraversable == 0 || !parentEntity->isContainer() ) {
			return false;
		}
		if ( wantedParse && parsed == 0 ) {
			return false;
		}
		bool reexport = false;
		if ( s != 0 && s->node != 0 ) {
			if ( parsed != 0 ) {
				if ( !copyPrimitive( *s->node, *parsed ) ) {
					// brush <-> patch under the same id: swap the node
					scene::Node* oldParent = nodeOf( s->sceneParent );
					if ( oldParent != 0 && isChildOf( *oldParent, *s->node ) ) {
						Node_getTraversable( *oldParent )->erase( *s->node );
					}
					parsed->m_layer = s->node->m_layer;
					setNode( *s, t.id, parsed );
					s->attached = false;
				}
				reexport = true;
			}
			if ( !s->attached || s->sceneParent != t.st.parent ) {
				scene::Node* node = s->node;
				node->IncRef();
				scene::Node* oldParent = nodeOf( s->sceneParent );
				if ( oldParent != 0 && oldParent != ps->node && Node_getEntity( *oldParent ) != 0 && isChildOf( *oldParent, *node ) ) {
					Node_getTraversable( *oldParent )->erase( *node );
				}
				if ( !isChildOf( *ps->node, *node ) ) {
					parentTraversable->insert( *node );
				}
				node->DecRef();
				s->attached = true;
				s->sceneParent = t.st.parent;
			}
		}
		else
		{
			if ( parsed == 0 ) {
				return false;
			}
			parsed->m_layer = GlobalSceneGraph().currentLayer();
			parentTraversable->insert( *parsed );
			s = &m_shadow[t.id];
			setNode( *s, t.id, parsed );
			s->attached = true;
			s->sceneParent = t.st.parent;
			reexport = true;
		}
		if ( reexport ) {
			s->localText = exportPrimitive( *s->node );
		}
		commit( t.id, *s, t.st, t.version, nodeBox( *s->node ) );
		return true;
	}

	/// makes the scene (and the shadow) match the given states. Returns per-target success.
	std::vector<char> applyTargets( const std::vector<Target>& targets ){
		std::vector<char> ok( targets.size(), 0 );
		if ( targets.empty() || !sceneReady() ) {
			return ok;
		}
		++m_applying;

		std::vector<std::size_t> order( targets.size() );
		std::iota( order.begin(), order.end(), 0 );
		const auto rank = [&]( std::size_t i ) -> int {
			const Target& t = targets[i];
			if ( t.st.exists ) {
				return t.st.kind == kEntity ? 0 : 1;
			}
			Shadow* s = find( t.id );
			return ( s != 0 && s->st.kind == kEntity ) ? 3 : 2;
		};
		std::vector<int> ranks( targets.size() );
		for ( std::size_t i = 0; i < targets.size(); ++i ) ranks[i] = rank( i );
		std::stable_sort( order.begin(), order.end(), [&]( std::size_t a, std::size_t b ){ return ranks[a] < ranks[b]; } );

		std::vector<std::size_t> parseIndex;
		std::vector<const QByteArray*> texts;
		std::vector<char> wantedParse( targets.size(), 0 );
		for ( std::size_t i = 0; i < targets.size(); ++i )
		{
			const Target& t = targets[i];
			if ( t.st.exists && t.st.kind != kEntity ) {
				Shadow* s = find( t.id );
				if ( t.force || s == 0 || s->node == 0 || s->st.text != t.st.text ) {
					parseIndex.push_back( i );
					texts.push_back( &t.st.text );
					wantedParse[i] = 1;
				}
			}
		}
		std::vector<scene::Node*> parsedNodes;
		parsePrimitives( texts, parsedNodes );
		std::vector<scene::Node*> parsed( targets.size(), 0 );
		for ( std::size_t i = 0; i < parseIndex.size(); ++i ) parsed[parseIndex[i]] = parsedNodes[i];

		bool entitiesTouched = false;
		for ( std::size_t index : order )
		{
			const Target& t = targets[index];
			Shadow* s = find( t.id );
			if ( !t.st.exists ) {
				entitiesTouched |= ( s != 0 && s->st.kind == kEntity );
				ok[index] = applyDelete( t.id, s );
			}
			else if ( t.st.kind == kEntity ) {
				entitiesTouched = true;
				ok[index] = applyEntity( t, s );
			}
			else
			{
				ok[index] = applyPrimitive( t, s, parsed[index], wantedParse[index] != 0 );
			}
			if ( ok[index] && t.setFlags && t.st.exists ) {
				if ( Shadow* done = find( t.id ) ) {
					done->flags = t.flags;
				}
			}
		}
		for ( scene::Node* node : parsedNodes )
		{
			if ( node != 0 ) {
				node->DecRef();
			}
		}
		if ( entitiesTouched ) {
			Map_FindWorldspawn( g_map );
		}
		--m_applying;
		m_changedSinceAutosave = true;
		Map_SetModified( g_map, true );
		SceneChangeNotify();
		return ok;
	}

	// ------------------------------------------------------------ local operations

	void scheduleFlush(){
		if ( active() && !m_flushTimer.isActive() ) {
			m_flushTimer.start();
		}
	}

	/// diff the scene against the shadow, enforce ownership, send what is left
	void flushLocal(){
		if ( !active() || !sceneReady() || m_applying != 0 ) {
			return;
		}
		if ( m_opDepth != 0 || m_awaitingSnapshot || ( m_role == eClient && !m_joined ) ) {
			return; // retried by the fallback in tick()
		}
		const QByteArray commands = m_commands;
		m_commands.clear();
		const bool full = m_fullScan;
		m_fullScan = false;

		std::vector<Change> changes;
		scan( full, changes );
		if ( changes.empty() ) {
			scheduleSelectionSync();
			return;
		}

		const bool findReplace = commands.contains( "textureFindReplace" );
		std::vector<char> deny( changes.size(), 0 );
		quint32 blocker = 0;
		int blockedLock = 0, blockedManual = 0;
		for ( std::size_t i = 0; i < changes.size(); ++i )
		{
			const Change& c = changes[i];
			const Shadow* before = c.isNew ? 0 : find( c.id );
			quint32 who = 0;
			if ( !allowed( m_myId, c.id, before, c.after, c.box, &who ) ) {
				deny[i] = 1;
				blocker = who;
				++blockedLock;
			}
			else if ( findReplace && before != 0 && ( before->flags & FLAG_MANUAL_TEXTURING ) && before->st.kind != kEntity && c.after.exists ) {
				deny[i] = 1;
				++blockedManual;
			}
		}
		// an entity can't go while one of its children has to stay, and a child can't stay without its entity
		for ( std::size_t i = 0; i < changes.size(); ++i )
		{
			if ( deny[i] && !changes[i].after.exists ) {
				const Shadow* s = find( changes[i].id );
				if ( s != 0 && s->st.kind != kEntity ) {
					for ( std::size_t j = 0; j < changes.size(); ++j )
					{
						if ( changes[j].id == s->st.parent && !changes[j].after.exists ) {
							deny[j] = 1;
						}
					}
				}
			}
		}
		for ( std::size_t i = 0; i < changes.size(); ++i )
		{
			if ( deny[i] && changes[i].isNew && changes[i].after.kind == kEntity ) {
				for ( std::size_t j = 0; j < changes.size(); ++j )
				{
					if ( changes[j].isNew && changes[j].after.exists && changes[j].after.parent == changes[i].id ) {
						deny[j] = 1;
					}
				}
			}
		}

		// revert what we may not do
		std::vector<Target> reverts;
		for ( std::size_t i = 0; i < changes.size(); ++i )
		{
			if ( !deny[i] ) {
				continue;
			}
			const Change& c = changes[i];
			if ( c.isNew ) {
				if ( c.after.kind != kEntity ) {
					removeLooseNode( c );
				}
			}
			else if ( Shadow* s = find( c.id ) ) {
				Target t;
				t.id = c.id;
				t.st = s->st;
				t.version = s->version;
				t.force = true;
				reverts.push_back( t );
			}
		}
		for ( std::size_t i = 0; i < changes.size(); ++i )
		{
			if ( deny[i] && changes[i].isNew && changes[i].after.kind == kEntity ) {
				removeLooseNode( changes[i] );
			}
		}
		if ( !reverts.empty() ) {
			applyTargets( reverts );
		}
		if ( blockedLock != 0 ) {
			status( QString( "%1 change(s) reverted: owned by %2" ).arg( blockedLock ).arg( peerName( blocker ) ) );
		}
		if ( blockedManual != 0 ) {
			status( QString( "%1 object(s) skipped by find/replace: Manual Texturing Only" ).arg( blockedManual ) );
		}

		// commit + send the rest
		std::vector<Rec> recs;
		UndoEntry entry;
		for ( std::size_t i = 0; i < changes.size(); ++i )
		{
			if ( deny[i] ) {
				continue;
			}
			const Change& c = changes[i];
			Shadow* s = find( c.id );
			UndoItem item;
			item.id = c.id;
			if ( s != 0 ) {
				item.before = s->st;
			}
			item.after = c.after;
			entry.push_back( item );

			Rec rec;
			rec.id = c.id;
			rec.st = c.after;
			rec.version = s != 0 ? s->version : 0;
			rec.box = c.box;
			if ( c.after.exists ) {
				if ( s == 0 ) {
					s = &m_shadow[c.id];
					setNode( *s, c.id, c.node );
					s->epoch = m_epoch;
				}
				s->attached = true;
				s->sceneParent = c.after.parent;
				s->localText = c.localText;
				rec.flags = s->flags;
				commit( c.id, *s, c.after, rec.version + 1, c.box );
			}
			else
			{
				eraseShadow( c.id );
			}
			recs.push_back( rec );
		}
		if ( recs.empty() ) {
			scheduleSelectionSync();
			return;
		}
		m_undo.push_back( entry );
		if ( m_undo.size() > 512 ) {
			m_undo.erase( m_undo.begin() );
		}
		m_redo.clear();
		m_changedSinceAutosave = true;
		sendLocalOp( recs );
		scheduleSelectionSync();
	}

	void removeLooseNode( const Change& c ){
		if ( c.node == 0 ) {
			return;
		}
		++m_applying;
		scene::Node& root = GlobalSceneGraph().root();
		if ( c.after.kind == kEntity ) {
			if ( isChildOf( root, *c.node ) ) {
				Node_getTraversable( root )->erase( *c.node );
			}
		}
		else
		{
			scene::Node* parent = 0;
			forEachChild( root, [&]( scene::Node& entity ){
				if ( parent == 0 && isChildOf( entity, *c.node ) ) {
					parent = &entity;
				}
			} );
			if ( parent != 0 ) {
				Node_getTraversable( *parent )->erase( *c.node );
			}
		}
		--m_applying;
		SceneChangeNotify();
	}

	void sendLocalOp( std::vector<Rec>& recs ){
		if ( m_role == eHost ) {
			for ( Rec& rec : recs ) rec.version += 1; // relay carries the new version
			broadcastOp( m_myId, recs, 0 );
		}
		else if ( m_role == eClient ) {
			const quint32 opNo = ++m_opNo;
			std::vector<NetId>& ids = m_pendingOps[opNo];
			for ( const Rec& rec : recs )
			{
				ids.push_back( rec.id );
				++m_pending[rec.id];
				m_stash.erase( rec.id );
			}
			Out out;
			out.s << opNo << recs;
			sendToHost( mOp, out.data );
		}
	}

	// ------------------------------------------------------------ session undo / redo

	void undoRedo( bool redo ){
		if ( !active() || !sceneReady() ) {
			return;
		}
		flushLocal();
		std::vector<UndoEntry>& from = redo ? m_redo : m_undo;
		std::vector<UndoEntry>& to = redo ? m_undo : m_redo;
		if ( from.empty() ) {
			status( redo ? "Redo: nothing to redo" : "Undo: nothing to undo" );
			return;
		}
		const UndoEntry entry = from.back();
		from.pop_back();

		std::vector<Target> targets;
		std::vector<UndoItem> done;
		int skipped = 0;
		for ( const UndoItem& item : entry )
		{
			const State& want = redo ? item.after : item.before;
			const State& expect = redo ? item.before : item.after;
			Shadow* s = find( item.id );
			State current;
			if ( s != 0 ) {
				current = s->st;
			}
			quint32 who = 0;
			Box wantBox; // unknown until it exists; claims are checked against the current box
			if ( !( current == expect ) || !allowed( m_myId, item.id, s, want, s != 0 ? s->box : wantBox, &who ) ) {
				++skipped;
				continue;
			}
			if ( want.exists && want.kind != kEntity && want.parent != 0 && find( want.parent ) == 0 ) {
				// parent entity is gone, unless this very entry brings it back
				const bool restored = std::any_of( entry.begin(), entry.end(), [&]( const UndoItem& other ){
					return other.id == want.parent && ( redo ? other.after : other.before ).exists;
				} );
				if ( !restored ) {
					++skipped;
					continue;
				}
			}
			Target t;
			t.id = item.id;
			t.st = want;
			t.version = ( s != 0 ? s->version : 0 ) + 1;
			targets.push_back( t );
			done.push_back( item );
		}
		if ( targets.empty() ) {
			status( QString( "%1: nothing left to do, %2 object(s) were changed by someone else" ).arg( redo ? "Redo" : "Undo" ).arg( skipped ) );
			return;
		}
		std::vector<Rec> recs;
		std::vector<quint32> baseVersions;
		for ( const Target& t : targets ) baseVersions.push_back( t.version - 1 );
		const std::vector<char> ok = applyTargets( targets );
		UndoEntry inverse;
		for ( std::size_t i = 0; i < targets.size(); ++i )
		{
			if ( !ok[i] ) {
				++skipped;
				continue;
			}
			inverse.push_back( done[i] );
			Rec rec;
			rec.id = targets[i].id;
			rec.st = targets[i].st;
			rec.version = baseVersions[i];
			if ( Shadow* s = find( rec.id ) ) {
				rec.box = s->box;
				rec.flags = s->flags;
			}
			recs.push_back( rec );
		}
		if ( !inverse.empty() ) {
			to.push_back( inverse );
		}
		if ( !recs.empty() ) {
			sendLocalOp( recs );
		}
		status( skipped == 0 ? QString( redo ? "Redo" : "Undo" )
		        : QString( "%1: %2 object(s) skipped (changed or owned by someone else)" ).arg( redo ? "Redo" : "Undo" ).arg( skipped ) );
		scheduleSelectionSync();
	}

	// ------------------------------------------------------------ networking plumbing

	/// test aid: MULTIRADIANT_LAG_MS delays everything this instance sends, to rehearse real latency
	struct Delayed
	{
		qint64 due;
		QPointer<QTcpSocket> sock;
		QByteArray bytes;
	};
	static std::deque<Delayed>& delayed(){
		static std::deque<Delayed> queue;
		return queue;
	}
	static int lagMs(){
		static const int lag = qEnvironmentVariableIntValue( "MULTIRADIANT_LAG_MS" );
		return lag;
	}
	static void pumpDelayed(){
		std::deque<Delayed>& queue = delayed();
		const qint64 now = QDateTime::currentMSecsSinceEpoch();
		while ( !queue.empty() && queue.front().due <= now )
		{
			if ( queue.front().sock != 0 && queue.front().sock->state() == QAbstractSocket::ConnectedState ) {
				queue.front().sock->write( queue.front().bytes );
			}
			queue.pop_front();
		}
	}
	static void sendFrame( QTcpSocket* sock, quint8 type, const QByteArray& payload ){
		if ( sock == 0 || sock->state() != QAbstractSocket::ConnectedState ) {
			return;
		}
		QByteArray body;
		if ( payload.size() > 512 ) {
			type |= 0x80;
			body = qCompress( payload, 3 );
		}
		else
		{
			body = payload;
		}
		char header[5];
		qToBigEndian<quint32>( static_cast<quint32>( body.size() + 1 ), reinterpret_cast<uchar*>( header ) );
		header[4] = static_cast<char>( type );
		if ( lagMs() > 0 ) {
			delayed().push_back( Delayed{ QDateTime::currentMSecsSinceEpoch() + lagMs(), sock, QByteArray( header, 5 ) + body } );
			return;
		}
		sock->write( header, 5 );
		sock->write( body );
	}
	void sendToHost( quint8 type, const QByteArray& payload ){
		sendFrame( m_sock, type, payload );
	}
	void sendToPeer( quint32 peerId, quint8 type, const QByteArray& payload ){
		for ( auto& conn : m_conns )
		{
			if ( !conn->dead && conn->id == peerId ) {
				sendFrame( conn->sock, type, payload );
			}
		}
	}
	void broadcast( quint8 type, const QByteArray& payload, quint32 except = 0 ){
		for ( auto& conn : m_conns )
		{
			if ( !conn->dead && conn->id != 0 && conn->id != except ) {
				sendFrame( conn->sock, type, payload );
			}
		}
	}

	/// extracts complete frames from \p buf; \p alive is re-checked after every frame
	template<typename Handler, typename Alive>
	void pump( QByteArray& buf, Handler handler, Alive alive ){
		while ( alive() && buf.size() >= 5 )
		{
			const quint32 length = qFromBigEndian<quint32>( reinterpret_cast<const uchar*>( buf.constData() ) );
			if ( length == 0 || length > 0x20000000u ) {
				handler( 0, QByteArray() ); // protocol error
				return;
			}
			if ( static_cast<quint32>( buf.size() ) < 4 + length ) {
				return;
			}
			quint8 type = static_cast<quint8>( buf.at( 4 ) );
			QByteArray payload = buf.mid( 5, static_cast<int>( length - 1 ) );
			buf.remove( 0, static_cast<int>( 4 + length ) );
			if ( type & 0x80 ) {
				type &= 0x7f;
				payload = qUncompress( payload );
			}
			handler( type, payload );
		}
	}

	// ------------------------------------------------------------ host

	bool startHost( int port, const QString& password ){
		leave( QString() );
		if ( !sceneReady() ) {
			return false;
		}
		m_server = new QTcpServer( &m_ctx );
		if ( !m_server->listen( QHostAddress::Any, static_cast<quint16>( port ) ) ) {
			const QString error = m_server->errorString();
			delete m_server;
			m_server = 0;
			status( QString( "could not listen on port %1: %2" ).arg( port ).arg( error ) );
			return false;
		}
		QObject::connect( m_server, &QTcpServer::newConnection, &m_ctx, [this](){ hostAccept(); } );
		clearState();
		m_role = eHost;
		m_myId = 1;
		m_idCounter = 0;
		m_nextPeerId = 2;
		m_password = password;
		Map_FindOrInsertWorldspawn( g_map );
		rebuildFromScene();
		GlobalUndoSystem().clear();
		sessionBegin();
		QStringList addresses;
		for ( const QHostAddress& address : QNetworkInterface::allAddresses() )
		{
			if ( address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback() ) {
				addresses << address.toString();
			}
		}
		status( QString( "hosting on port %1 (%2 objects). Your addresses: %3" ).arg( port ).arg( m_count ).arg( addresses.join( ", " ) ) );
		return true;
	}

	void hostAccept(){
		while ( m_server != 0 && m_server->hasPendingConnections() )
		{
			QTcpSocket* sock = m_server->nextPendingConnection();
			sock->setSocketOption( QAbstractSocket::LowDelayOption, 1 );
			m_conns.emplace_back( new Peer );
			Peer* peer = m_conns.back().get();
			peer->sock = sock;
			peer->lastSeen.start();
			QObject::connect( sock, &QTcpSocket::readyRead, &m_ctx, [this, peer](){
				if ( peer->dead ) {
					return;
				}
				peer->buf += peer->sock->readAll();
				peer->lastSeen.restart();
				pump( peer->buf, [this, peer]( quint8 type, const QByteArray& payload ){ hostHandle( peer, type, payload ); },
				      [peer](){ return !peer->dead; } );
			} );
			QObject::connect( sock, &QTcpSocket::disconnected, &m_ctx, [this, peer](){ hostDrop( peer, "disconnected" ); } );
		}
	}

	void hostDrop( Peer* peer, const QString& why ){
		if ( peer->dead ) {
			return;
		}
		peer->dead = true;
		const quint32 id = peer->id;
		peer->sock->disconnect( &m_ctx );
		peer->sock->disconnectFromHost();
		peer->sock->deleteLater();
		QTimer::singleShot( 0, &m_ctx, [this](){
			m_conns.erase( std::remove_if( m_conns.begin(), m_conns.end(), []( const std::unique_ptr<Peer>& p ){ return p->dead; } ), m_conns.end() );
		} );
		if ( id == 0 ) {
			return;
		}
		status( QString( "%1 left (%2)" ).arg( peerName( id ) ).arg( why ) );
		m_peers.erase( id );
		m_locks.erase( id );
		{
			Out out;
			out.s << id << std::vector<NetId>();
			broadcast( mLocks, out.data );
		}
		const std::size_t claims = m_claims.size();
		m_claims.erase( std::remove_if( m_claims.begin(), m_claims.end(), [id]( const Claim& c ){ return c.owner == id; } ), m_claims.end() );
		if ( claims != m_claims.size() ) {
			broadcastClaims();
		}
		broadcastPeers();
		autosaveNow( "peerleft" );
		SceneChangeNotify();
	}

	void broadcastPeers(){
		Out out;
		out.s << quint32( m_peers.size() + 1 );
		out.s << m_myId << QString( g_mrName.c_str() );
		for ( const auto& [id, info] : m_peers ) out.s << id << info.name;
		broadcast( mPeers, out.data );
	}
	void broadcastClaims(){
		Out out;
		out.s << m_claims;
		broadcast( mClaims, out.data );
		SceneChangeNotify();
	}

	QByteArray snapshotPayload(){
		std::vector<Rec> recs;
		collectSnapshot( recs );
		Out out;
		out.s << m_seq << recs;
		out.s << quint32( m_locks.size() );
		for ( const auto& [peer, ids] : m_locks )
		{
			out.s << peer << std::vector<NetId>( ids.begin(), ids.end() );
		}
		out.s << m_claims;
		return out.data;
	}
	/// all synced objects, in scene order (so everybody ends up with the same entity/brush order)
	void collectSnapshot( std::vector<Rec>& recs ){
		recs.clear();
		recs.reserve( m_shadow.size() );
		std::unordered_set<NetId> done;
		const auto add = [&]( NetId id, const Shadow& s ){
			Rec rec;
			rec.id = id;
			rec.st = s.st;
			rec.version = s.version;
			rec.flags = s.flags;
			rec.box = s.box;
			recs.push_back( rec );
			done.insert( id );
		};
		const auto addNode = [&]( scene::Node& node ) -> bool {
			const auto it = m_idOf.find( &node );
			if ( it == m_idOf.end() ) {
				return false;
			}
			const Shadow* s = find( it->second );
			if ( s == 0 || !s->st.exists ) {
				return false;
			}
			add( it->second, *s );
			return true;
		};
		if ( sceneReady() ) {
			forEachChild( GlobalSceneGraph().root(), [&]( scene::Node& entity ){
				if ( addNode( entity ) ) {
					forEachChild( entity, [&]( scene::Node& child ){ addNode( child ); } );
				}
			} );
		}
		for ( int pass = 0; pass < 2; ++pass )
		{
			for ( const auto& [id, s] : m_shadow )
			{
				if ( s.st.exists && ( s.st.kind == kEntity ) == ( pass == 0 ) && done.find( id ) == done.end() ) {
					add( id, s );
				}
			}
		}
	}

	/// relays an accepted operation: full records to everybody but its author
	void broadcastOp( quint32 from, const std::vector<Rec>& recs, quint32 exceptPeer ){
		if ( recs.empty() ) {
			return;
		}
		++m_seq;
		Out out;
		out.s << from << recs;
		broadcast( mOp, out.data, exceptPeer );
	}

	void hostHandle( Peer* peer, quint8 type, const QByteArray& payload ){
		QDataStream in( payload );
		in_init( in );
		if ( type == 0 ) {
			hostDrop( peer, "protocol error" );
			return;
		}
		if ( peer->id == 0 ) {
			if ( type != mHello ) {
				hostDrop( peer, "no hello" );
				return;
			}
			quint32 protocol;
			QString name, game, password;
			qint32 brushType;
			in >> protocol >> name >> game >> brushType >> password;
			QString reason;
			if ( protocol != c_protocol ) {
				reason = QString( "different multiradiant version (host protocol %1, yours %2)" ).arg( c_protocol ).arg( protocol );
			}
			else if ( game != QString( gamename_get() ) ) {
				reason = QString( "host is mapping for game '%1', you are set up for '%2'" ).arg( gamename_get() ).arg( game );
			}
			else if ( password != m_password ) {
				reason = "wrong password";
			}
			else if ( !sceneReady() ) {
				reason = "host has no map loaded";
			}
			if ( !reason.isEmpty() ) {
				Out out;
				out.s << reason;
				sendFrame( peer->sock, mReject, out.data );
				peer->sock->flush();
				hostDrop( peer, reason );
				return;
			}
			flushLocal();
			peer->id = m_nextPeerId++;
			PeerInfo info;
			info.name = name.left( 32 );
			m_peers[peer->id] = info;
			{
				Out out;
				out.s << peer->id << QString( g_mrName.c_str() ) << QFileInfo( Map_Name( g_map ) ).completeBaseName() << qint32( GlobalBrushCreator().getFormat() );
				sendFrame( peer->sock, mWelcome, out.data );
			}
			broadcastPeers();
			sendFrame( peer->sock, mSnapshot, snapshotPayload() );
			status( QString( "%1 joined" ).arg( info.name ) );
			return;
		}

		switch ( type )
		{
		case mOp:
			hostHandleOp( peer, in );
			break;
		case mSel:
			{
				std::vector<NetId> ids;
				in >> ids;
				std::unordered_set<NetId>& mine = m_locks[peer->id];
				mine.clear();
				std::vector<NetId> granted, denied;
				for ( NetId id : ids )
				{
					const quint32 owner = lockOwner( id );
					if ( owner != 0 && owner != peer->id ) {
						denied.push_back( id );
					}
					else
					{
						mine.insert( id );
						granted.push_back( id );
					}
				}
				Out out;
				out.s << peer->id << granted;
				broadcast( mLocks, out.data );
				if ( !denied.empty() ) {
					Out deny;
					deny.s << denied;
					sendFrame( peer->sock, mDeny, deny.data );
				}
				scheduleSelectionSync(); // my own selection may now collide
			}
			break;
		case mPresence:
			{
				PeerInfo& info = m_peers[peer->id];
				readPresence( in, info );
				Out out;
				out.s << peer->id;
				out.data.append( payload );
				broadcast( mPresence, out.data, peer->id );
				SceneChangeNotify();
			}
			break;
		case mClaimReq:
			{
				bool add;
				in >> add;
				if ( add ) {
					Box box;
					in >> box;
					hostAddClaim( peer->id, box );
				}
				else
				{
					quint32 claimId;
					in >> claimId;
					hostRemoveClaim( peer->id, claimId );
				}
			}
			break;
		case mFlagReq:
			{
				std::vector<NetId> ids;
				quint8 flag;
				bool on;
				in >> ids >> flag >> on;
				hostSetFlags( ids, flag, on );
			}
			break;
		case mCheckOk:
			{
				quint32 seq;
				in >> seq;
				if ( seq == m_checkSeq ) {
					peer->checkOk = true;
					hostEvaluateCheck();
				}
			}
			break;
		case mResyncReq:
			status( QString( "%1 was out of sync, resending the map" ).arg( peerName( peer->id ) ) );
			flushLocal();
			sendFrame( peer->sock, mSnapshot, snapshotPayload() );
			break;
		case mPing:
			sendFrame( peer->sock, mPong, QByteArray() );
			break;
		case mPong:
			break;
		default:
			break;
		}
	}

	void hostHandleOp( Peer* peer, QDataStream& in ){
		quint32 opNo;
		std::vector<Rec> recs;
		in >> opNo >> recs;
		if ( in.status() != QDataStream::Ok ) {
			hostDrop( peer, "bad operation" );
			return;
		}
		flushLocal(); // my own pending edits go first, so validation sees them

		std::vector<Target> targets;
		std::vector<std::size_t> targetRec;
		std::vector<char> rejected( recs.size(), 0 );
		std::unordered_set<NetId> created;
		std::unordered_set<NetId> removed;
		for ( std::size_t i = 0; i < recs.size(); ++i )
		{
			const Rec& rec = recs[i];
			Shadow* s = find( rec.id );
			const quint32 current = s != 0 ? s->version : 0;
			quint32 who = 0;
			bool ok = rec.version == current && allowed( peer->id, rec.id, s, rec.st, rec.box, &who );
			if ( ok && rec.st.exists ) {
				if ( rec.st.kind == kEntity ) {
					ok = rec.st.parent == 0;
				}
				else
				{
					Shadow* ps = find( rec.st.parent );
					ok = ( ( ps != 0 && ps->st.kind == kEntity ) || created.count( rec.st.parent ) != 0 ) && removed.count( rec.st.parent ) == 0;
				}
				if ( ok && s != 0 && s->st.kind != rec.st.kind && ( s->st.kind == kEntity || rec.st.kind == kEntity ) ) {
					ok = false;
				}
			}
			if ( !ok ) {
				rejected[i] = 1;
				continue;
			}
			if ( rec.st.exists && rec.st.kind == kEntity ) {
				created.insert( rec.id );
			}
			if ( !rec.st.exists ) {
				removed.insert( rec.id );
			}
			Target t;
			t.id = rec.id;
			t.st = rec.st;
			t.version = current + 1;
			targets.push_back( t );
			targetRec.push_back( i );
		}
		const std::vector<char> ok = applyTargets( targets );
		std::vector<Rec> accepted;
		for ( std::size_t i = 0; i < targets.size(); ++i )
		{
			if ( !ok[i] ) {
				rejected[targetRec[i]] = 1;
				continue;
			}
			Rec rec = recs[targetRec[i]];
			rec.version = targets[i].version;
			if ( Shadow* s = find( rec.id ) ) {
				rec.box = s->box;
				rec.flags = s->flags;
			}
			accepted.push_back( rec );
		}
		std::vector<Rec> corrections;
		std::vector<NetId> rejectedIds;
		for ( std::size_t i = 0; i < recs.size(); ++i )
		{
			if ( !rejected[i] ) {
				continue;
			}
			rejectedIds.push_back( recs[i].id );
			Rec rec;
			rec.id = recs[i].id;
			if ( Shadow* s = find( rec.id ) ) {
				rec.st = s->st;
				rec.version = s->version;
				rec.flags = s->flags;
				rec.box = s->box;
			}
			corrections.push_back( rec );
		}
		if ( !corrections.empty() ) {
			Out out;
			out.s << corrections;
			sendFrame( peer->sock, mCorrect, out.data );
		}
		const bool counted = !accepted.empty();
		if ( counted ) {
			++m_seq;
			Out out;
			out.s << peer->id << accepted;
			broadcast( mOp, out.data, peer->id );
		}
		{
			Out out;
			out.s << opNo << counted << rejectedIds;
			sendFrame( peer->sock, mAck, out.data );
		}
		scheduleSelectionSync();
	}

	void hostAddClaim( quint32 owner, const Box& box ){
		if ( !box.valid ) {
			return;
		}
		for ( const Claim& claim : m_claims )
		{
			if ( claim.owner != owner && box_intersects( claim.box, box ) ) {
				const QString text = QString( "claim refused: overlaps a region of %1" ).arg( peerName( claim.owner ) );
				if ( owner == m_myId ) {
					status( text );
				}
				return;
			}
		}
		Claim claim;
		claim.id = m_nextClaimId++;
		claim.owner = owner;
		claim.box = box;
		m_claims.push_back( claim );
		status( QString( "%1 claimed a region" ).arg( peerName( owner ) ) );
		broadcastClaims();
		scheduleSelectionSync();
	}
	void hostRemoveClaim( quint32 actor, quint32 claimId ){
		const std::size_t size = m_claims.size();
		m_claims.erase( std::remove_if( m_claims.begin(), m_claims.end(), [&]( const Claim& c ){
			return c.owner == actor && ( claimId == 0 || c.id == claimId );
		} ), m_claims.end() );
		if ( size != m_claims.size() ) {
			status( QString( "%1 released %2 region claim(s)" ).arg( peerName( actor ) ).arg( size - m_claims.size() ) );
			broadcastClaims();
		}
	}
	void hostSetFlags( const std::vector<NetId>& ids, quint8 flag, bool on ){
		std::vector<NetId> done;
		for ( NetId id : ids )
		{
			if ( Shadow* s = find( id ) ) {
				s->flags = on ? ( s->flags | flag ) : ( s->flags & ~flag );
				done.push_back( id );
			}
		}
		if ( !done.empty() ) {
			Out out;
			out.s << done << flag << on;
			broadcast( mFlags, out.data );
		}
	}

	void hostSendCheck( bool full ){
		if ( m_role != eHost ) {
			return;
		}
		if ( full ) {
			m_fullScan = true;
			m_forceSyncedSave = true;
		}
		flushLocal();
		m_checkSeq = m_seq;
		bool anyone = false;
		for ( auto& conn : m_conns )
		{
			conn->checkOk = false;
			anyone |= ( !conn->dead && conn->id != 0 );
		}
		if ( !anyone ) {
			return;
		}
		Out out;
		out.s << m_seq << m_hash << m_count << full;
		broadcast( mCheck, out.data );
	}
	void hostEvaluateCheck(){
		if ( m_checkSeq != m_seq ) {
			return; // the map moved on, the next check will cover it
		}
		bool any = false;
		for ( auto& conn : m_conns )
		{
			if ( conn->dead || conn->id == 0 ) {
				continue;
			}
			any = true;
			if ( !conn->checkOk ) {
				return;
			}
		}
		if ( !any || m_agreedSeq == m_seq ) {
			return;
		}
		m_agreedSeq = m_seq;
		collectSnapshot( m_agreedSnapshot );
		m_haveAgreed = true;
		Out out;
		out.s << m_seq;
		broadcast( mSynced, out.data );
		agreedNow( m_forceSyncedSave );
		m_forceSyncedSave = false;
	}

	// ------------------------------------------------------------ client

	void join( const QString& host, int port, const QString& password ){
		leave( QString() );
		clearState();
		m_password = password;
		m_sock = new QTcpSocket( &m_ctx );
		m_sock->setSocketOption( QAbstractSocket::LowDelayOption, 1 );
		m_buf.clear();
		m_role = eClient;
		m_myId = 0;
		m_joined = false;
		m_awaitingSnapshot = true;
		m_lastHeard.start();
		QTcpSocket* sock = m_sock;
		QObject::connect( sock, &QTcpSocket::connected, &m_ctx, [this](){
			Out out;
			out.s << c_protocol << QString( g_mrName.c_str() ) << QString( gamename_get() ) << qint32( GlobalBrushCreator().getFormat() ) << m_password;
			sendToHost( mHello, out.data );
			status( "connected, waiting for the map..." );
		} );
		QObject::connect( sock, &QTcpSocket::readyRead, &m_ctx, [this, sock](){
			if ( m_sock != sock ) {
				return;
			}
			m_buf += sock->readAll();
			m_lastHeard.restart();
			pump( m_buf, [this]( quint8 type, const QByteArray& payload ){ clientHandle( type, payload ); },
			      [this, sock](){ return m_sock == sock && m_role == eClient; } );
		} );
		QObject::connect( sock, &QTcpSocket::disconnected, &m_ctx, [this, sock](){
			if ( m_sock == sock ) {
				leave( "connection to the host was lost" );
			}
		} );
		QObject::connect( sock, &QAbstractSocket::errorOccurred, &m_ctx, [this, sock]( QAbstractSocket::SocketError ){
			if ( m_sock == sock ) {
				leave( QString( "network error: %1" ).arg( sock->errorString() ) );
			}
		} );
		m_tick.start();
		status( QString( "connecting to %1:%2..." ).arg( host ).arg( port ) );
		sock->connectToHost( host, static_cast<quint16>( port ) );
	}

	void clientHandle( quint8 type, const QByteArray& payload ){
		QDataStream in( payload );
		in_init( in );
		switch ( type )
		{
		case 0:
			leave( "protocol error" );
			break;
		case mReject:
			{
				QString reason;
				in >> reason;
				leave( QString( "the host refused the connection: %1" ).arg( reason ) );
			}
			break;
		case mWelcome:
			{
				QString hostName;
				qint32 brushType;
				in >> m_myId >> hostName >> m_hostMapName >> brushType;
				m_idCounter = 0;
				// start from an empty map; the host's map arrives as a snapshot
				m_selfMapChange = true;
				savePrejoin();
				Map_Free();
				Map_New();
				if ( GlobalBrushCreator().getFormat() != static_cast<EBrushType>( brushType ) ) {
					GlobalBrushCreator().toggleFormat( static_cast<EBrushType>( brushType ) );
				}
				m_selfMapChange = false;
				GlobalUndoSystem().clear();
				m_joined = true;
				sessionBegin();
			}
			break;
		case mPeers:
			{
				quint32 n;
				in >> n;
				std::map<quint32, PeerInfo> peers;
				for ( quint32 i = 0; i < n; ++i )
				{
					quint32 id;
					QString name;
					in >> id >> name;
					if ( id == m_myId ) {
						continue;
					}
					const auto it = m_peers.find( id );
					PeerInfo info = it != m_peers.end() ? it->second : PeerInfo();
					info.name = name;
					peers[id] = info;
				}
				for ( const auto& [id, info] : peers )
				{
					if ( m_peers.find( id ) == m_peers.end() ) {
						status( QString( "%1 is in the session" ).arg( info.name ) );
					}
				}
				m_peers.swap( peers );
				SceneChangeNotify();
			}
			break;
		case mSnapshot:
			clientSnapshot( in );
			break;
		case mOp:
			{
				quint32 from;
				std::vector<Rec> recs;
				in >> from >> recs;
				++m_seq;
				clientApplyAuthoritative( recs );
			}
			break;
		case mCorrect:
			{
				std::vector<Rec> recs;
				in >> recs;
				clientApplyAuthoritative( recs );
			}
			break;
		case mAck:
			{
				quint32 opNo;
				bool counted;
				std::vector<NetId> rejectedIds;
				in >> opNo >> counted >> rejectedIds;
				if ( counted ) {
					++m_seq;
				}
				const auto it = m_pendingOps.find( opNo );
				if ( it == m_pendingOps.end() ) {
					break;
				}
				std::vector<Rec> release;
				for ( NetId id : it->second )
				{
					const bool wasRejected = std::find( rejectedIds.begin(), rejectedIds.end(), id ) != rejectedIds.end();
					if ( !wasRejected ) {
						m_stash.erase( id ); // accepted on top of whatever was stashed
					}
					const auto pending = m_pending.find( id );
					if ( pending != m_pending.end() && --pending->second <= 0 ) {
						m_pending.erase( pending );
						const auto stash = m_stash.find( id );
						if ( stash != m_stash.end() ) {
							release.push_back( stash->second );
							m_stash.erase( stash );
						}
					}
				}
				m_pendingOps.erase( it );
				if ( !release.empty() ) {
					applyRecs( release );
					status( QString( "%1 of your changes were overruled by the host" ).arg( release.size() ) );
				}
			}
			break;
		case mLocks:
			{
				quint32 peer;
				std::vector<NetId> ids;
				in >> peer >> ids;
				if ( peer != m_myId ) {
					std::unordered_set<NetId>& set = m_locks[peer];
					set.clear();
					set.insert( ids.begin(), ids.end() );
					if ( set.empty() ) {
						m_locks.erase( peer );
					}
					scheduleSelectionSync();
					SceneChangeNotify();
				}
			}
			break;
		case mDeny:
			{
				std::vector<NetId> ids;
				in >> ids;
				for ( NetId id : ids )
				{
					m_sentSelection.erase( id );
					if ( scene::Node* node = nodeOf( id ) ) {
						nodeSetSelected( *node, false );
					}
				}
				status( QString( "%1 object(s) deselected: someone else got there first" ).arg( ids.size() ) );
			}
			break;
		case mPresence:
			{
				quint32 peer;
				in >> peer;
				if ( peer != m_myId ) {
					readPresence( in, m_peers[peer] );
					SceneChangeNotify();
				}
			}
			break;
		case mClaims:
			in >> m_claims;
			scheduleSelectionSync();
			SceneChangeNotify();
			break;
		case mFlags:
			{
				std::vector<NetId> ids;
				quint8 flag;
				bool on;
				in >> ids >> flag >> on;
				for ( NetId id : ids )
				{
					if ( Shadow* s = find( id ) ) {
						s->flags = on ? ( s->flags | flag ) : ( s->flags & ~flag );
					}
				}
			}
			break;
		case mCheck:
			{
				quint32 seq, count;
				quint64 hash;
				bool full;
				in >> seq >> hash >> count >> full;
				if ( full ) {
					m_fullScan = true;
					m_forceSyncedSave = true;
				}
				flushLocal();
				if ( !m_pendingOps.empty() || m_awaitingSnapshot ) {
					break; // still in flight, the host will ask again
				}
				if ( hash == m_hash && count == m_count ) {
					Out out;
					out.s << seq;
					sendToHost( mCheckOk, out.data );
				}
				else
				{
					status( "out of sync with the host, resyncing..." );
					autosaveNow( "desync" );
					m_awaitingSnapshot = true;
					sendToHost( mResyncReq, QByteArray() );
				}
			}
			break;
		case mSynced:
			{
				quint32 seq;
				in >> seq;
				if ( seq == m_seq && m_pendingOps.empty() && !m_touched ) {
					agreedNow( m_forceSyncedSave );
					m_forceSyncedSave = false;
				}
			}
			break;
		case mPing:
			sendToHost( mPong, QByteArray() );
			break;
		default:
			break;
		}
	}

	void applyRecs( const std::vector<Rec>& recs ){
		std::vector<Target> targets;
		for ( const Rec& rec : recs )
		{
			Target t;
			t.id = rec.id;
			t.st = rec.st;
			t.version = rec.version;
			t.setFlags = true;
			t.flags = rec.flags;
			targets.push_back( t );
		}
		applyTargets( targets );
	}

	/// host said so: apply now, or park it while my own change to that object is still in flight
	void clientApplyAuthoritative( const std::vector<Rec>& recs ){
		std::vector<Rec> now;
		for ( const Rec& rec : recs )
		{
			if ( m_pending.find( rec.id ) != m_pending.end() ) {
				m_stash[rec.id] = rec;
			}
			else
			{
				now.push_back( rec );
			}
		}
		applyRecs( now );
		scheduleSelectionSync();
	}

	void clientSnapshot( QDataStream& in ){
		std::vector<Rec> recs;
		in >> m_seq >> recs;
		quint32 lockSets;
		in >> lockSets;
		m_locks.clear();
		for ( quint32 i = 0; i < lockSets; ++i )
		{
			quint32 peer;
			std::vector<NetId> ids;
			in >> peer >> ids;
			if ( peer != m_myId ) {
				m_locks[peer].insert( ids.begin(), ids.end() );
			}
		}
		in >> m_claims;
		if ( in.status() != QDataStream::Ok || !sceneReady() ) {
			leave( "bad snapshot" );
			return;
		}
		ScopeDisableScreenUpdates disableScreenUpdates( "Receiving map...", "MultiRadiant" );
		std::unordered_set<NetId> keep;
		std::vector<Target> targets;
		for ( const Rec& rec : recs )
		{
			keep.insert( rec.id );
			Shadow* s = find( rec.id );
			if ( s != 0 && s->st == rec.st ) {
				s->version = rec.version;
				s->flags = rec.flags;
				continue;
			}
			Target t;
			t.id = rec.id;
			t.st = rec.st;
			t.version = rec.version;
			t.setFlags = true;
			t.flags = rec.flags;
			targets.push_back( t );
		}
		for ( const auto& [id, s] : m_shadow )
		{
			if ( keep.find( id ) == keep.end() ) {
				Target t;
				t.id = id;
				targets.push_back( t );
			}
		}
		const std::vector<char> ok = applyTargets( targets );
		const std::size_t failed = std::count( ok.begin(), ok.end(), 0 );
		m_pendingOps.clear();
		m_pending.clear();
		m_stash.clear();
		m_undo.clear();
		m_redo.clear();
		m_awaitingSnapshot = false;
		m_touched = true; // local edits made while waiting get diffed against the new state
		status( QString( "map synced: %1 objects%2" ).arg( m_count ).arg( failed != 0 ? QString( ", %1 could not be created" ).arg( failed ) : QString() ) );
		scheduleFlush();
		scheduleSelectionSync();
	}

	// ------------------------------------------------------------ presence + selection ownership

	static void readPresence( QDataStream& in, PeerInfo& info ){
		in >> info.hasCamera;
		for ( int i = 0; i < 3; ++i ) in >> info.camOrigin[i];
		for ( int i = 0; i < 3; ++i ) in >> info.camAngles[i];
		in >> info.boxes;
	}

	void sendPresence(){
		if ( !sceneReady() || g_pParentWnd == 0 || g_pParentWnd->GetCamWnd() == 0 ) {
			return;
		}
		Out out;
		CamWnd& camwnd = *g_pParentWnd->GetCamWnd();
		const Vector3 origin = Camera_getOrigin( camwnd );
		const Vector3 angles = Camera_getAngles( camwnd );
		out.s << true;
		for ( int i = 0; i < 3; ++i ) out.s << float( origin[i] );
		for ( int i = 0; i < 3; ++i ) out.s << float( angles[i] );
		std::vector<Box> boxes;
		if ( GlobalSelectionSystem().countSelected() != 0 ) {
			class Collect final : public SelectionSystem::Visitor
			{
				std::vector<Box>& m_boxes;
			public:
				Collect( std::vector<Box>& boxes ) : m_boxes( boxes ){
				}
				void visit( scene::Instance& instance ) const override {
					if ( m_boxes.size() <= 64 ) {
						m_boxes.push_back( box_from_aabb( instance.worldAABB() ) );
					}
				}
			};
			GlobalSelectionSystem().foreachSelected( Collect( boxes ) );
			if ( boxes.size() > 64 ) {
				boxes.clear();
				boxes.push_back( box_from_aabb( GlobalSelectionSystem().getBoundsSelected() ) );
			}
		}
		out.s << boxes;
		if ( out.data == m_lastPresence ) {
			return;
		}
		m_lastPresence = out.data;
		if ( m_role == eHost ) {
			Out wrapped;
			wrapped.s << m_myId;
			wrapped.data.append( out.data );
			broadcast( mPresence, wrapped.data );
		}
		else if ( m_joined ) {
			sendToHost( mPresence, out.data );
		}
	}

	void scheduleSelectionSync(){
		if ( active() && !m_selTimer.isActive() ) {
			m_selTimer.start();
		}
	}

	/// drops selections we may not have, then publishes ours as locks
	void syncSelection(){
		if ( !active() || !sceneReady() || m_applying != 0 || ( m_role == eClient && !m_joined ) ) {
			return;
		}
		std::vector<scene::Instance*> drop;
		std::unordered_set<NetId> mine;
		quint32 blocker = 0;
		class Collect final : public SelectionSystem::Visitor
		{
			Session& m_session;
			std::vector<scene::Instance*>& m_drop;
			std::unordered_set<NetId>& m_mine;
			quint32& m_blocker;
		public:
			Collect( Session& session, std::vector<scene::Instance*>& drop, std::unordered_set<NetId>& mine, quint32& blocker )
				: m_session( session ), m_drop( drop ), m_mine( mine ), m_blocker( blocker ){
			}
			void visit( scene::Instance& instance ) const override {
				scene::Node& node = instance.path().top();
				NetId id = 0;
				Shadow* s = m_session.findByNode( &node, &id );
				if ( s == 0 ) {
					return; // not synced yet; picked up after the next flush
				}
				quint32 owner = m_session.lockOwner( id );
				if ( owner == m_session.m_myId ) {
					owner = 0;
				}
				const bool group = s->st.kind == kEntity && Session::entityIsContainer( s->st.text );
				if ( owner == 0 && !group ) {
					owner = m_session.foreignClaim( m_session.m_myId, box_from_aabb( instance.worldAABB() ) );
				}
				if ( owner == 0 && s->st.kind == kEntity ) {
					// selecting an entity takes its primitives too: refuse if one of them is taken
					forEachChild( node, [&]( scene::Node& child ){
						const auto it = m_session.m_idOf.find( &child );
						if ( owner == 0 && it != m_session.m_idOf.end() ) {
							const quint32 childOwner = m_session.lockOwner( it->second );
							if ( childOwner != 0 && childOwner != m_session.m_myId ) {
								owner = childOwner;
							}
						}
					} );
				}
				if ( owner != 0 ) {
					m_blocker = owner;
					m_drop.push_back( &instance );
					return;
				}
				m_mine.insert( id );
				if ( s->st.kind == kEntity ) {
					forEachChild( node, [&]( scene::Node& child ){
						const auto it = m_session.m_idOf.find( &child );
						if ( it != m_session.m_idOf.end() ) {
							m_mine.insert( it->second );
						}
					} );
				}
			}
		};
		GlobalSelectionSystem().foreachSelected( Collect( *this, drop, mine, blocker ) );
		if ( !drop.empty() ) {
			for ( scene::Instance* instance : drop )
			{
				Instance_setSelected( *instance, false );
			}
			status( QString( "%1 object(s) can't be selected: owned by %2" ).arg( drop.size() ).arg( peerName( blocker ) ) );
			SceneChangeNotify();
		}
		if ( mine == m_sentSelection ) {
			return;
		}
		m_sentSelection = mine;
		const std::vector<NetId> ids( mine.begin(), mine.end() );
		if ( m_role == eHost ) {
			m_locks[m_myId] = mine;
			if ( mine.empty() ) {
				m_locks.erase( m_myId );
			}
			Out out;
			out.s << m_myId << ids;
			broadcast( mLocks, out.data );
		}
		else
		{
			Out out;
			out.s << ids;
			sendToHost( mSel, out.data );
		}
	}

	// ------------------------------------------------------------ files: autosave, synced checkpoint

	QString sessionDir(){
		QString dir;
		if ( !Map_Unnamed( g_map ) ) {
			const QFileInfo info( Map_Name( g_map ) );
			dir = info.absolutePath() + "/" + info.completeBaseName() + "_multiradiant";
		}
		else
		{
			dir = QString( SettingsPath_get() ) + "multiradiant/" + ( m_hostMapName.isEmpty() ? QString( "unnamed" ) : m_hostMapName );
		}
		QDir().mkpath( dir );
		return dir;
	}
	bool writeMap( const QString& path ){
		if ( !sceneReady() ) {
			return false;
		}
		return MapResource_saveFile( Map_getFormat( g_map ), GlobalSceneGraph().root(), Map_Traverse, path.toUtf8().constData() );
	}
	void autosaveNow( const char* tag ){
		if ( !sceneReady() ) {
			return;
		}
		const QString dir = sessionDir();
		const QString path = QString( "%1/%2_%3.map" ).arg( dir, tag, timestamp() );
		if ( writeMap( path ) ) {
			log( QString( "saved %1" ).arg( path ) );
		}
		m_changedSinceAutosave = false;
		m_lastAutosave = m_clock.elapsed();
		// keep the newest N rolling autosaves
		QDir d( dir );
		QStringList files = d.entryList( QStringList() << "autosave_*.map", QDir::Files, QDir::Name );
		while ( files.size() > std::max( 1, g_mrAutosaveKeep ) )
		{
			d.remove( files.takeFirst() );
		}
	}
	void savePrejoin(){
		if ( !sceneReady() ) {
			return;
		}
		bool any = false;
		forEachChild( GlobalSceneGraph().root(), [&]( scene::Node& ){ any = true; } );
		if ( !any ) {
			return;
		}
		const QString dir = QString( SettingsPath_get() ) + "multiradiant/prejoin";
		QDir().mkpath( dir );
		const QString path = QString( "%1/prejoin_%2.map" ).arg( dir, timestamp() );
		if ( writeMap( path ) ) {
			log( QString( "your previous map was saved to %1" ).arg( path ) );
		}
	}
	/// called when everybody verified the same state; the file itself is written at most once a minute
	void agreedNow( bool force ){
		m_syncedPending = true;
		m_syncedSeq = m_seq;
		if ( force || m_lastSyncedSave == 0 || m_clock.elapsed() - m_lastSyncedSave > 60000 ) {
			saveSynced();
		}
	}
	void saveSynced(){
		m_syncedPending = false;
		m_lastSyncedSave = m_clock.elapsed();
		const QString dir = sessionDir();
		const QString path = dir + "/synced.map";
		const QString previous = dir + "/synced_prev.map";
		if ( QFile::exists( path ) ) {
			QFile::remove( previous );
			QFile::rename( path, previous );
		}
		if ( writeMap( path ) ) {
			log( QString( "all mappers agree on the map: checkpoint %1" ).arg( path ) );
		}
	}

	/// host: throw away everything since the last agreed state
	void restoreAgreed(){
		if ( m_role != eHost ) {
			status( "only the host can restore the agreed state" );
			return;
		}
		if ( !m_haveAgreed ) {
			status( "no agreed state yet (it is recorded once another mapper has verified the map)" );
			return;
		}
		flushLocal();
		autosaveNow( "before_restore" );
		std::unordered_set<NetId> keep;
		std::vector<Target> targets;
		for ( const Rec& rec : m_agreedSnapshot )
		{
			keep.insert( rec.id );
			Shadow* s = find( rec.id );
			if ( s != 0 && s->st == rec.st ) {
				continue;
			}
			Target t;
			t.id = rec.id;
			t.st = rec.st;
			t.version = ( s != 0 ? s->version : 0 ) + 1;
			targets.push_back( t );
		}
		for ( const auto& [id, s] : m_shadow )
		{
			if ( keep.find( id ) == keep.end() ) {
				Target t;
				t.id = id;
				targets.push_back( t );
			}
		}
		applyTargets( targets );
		m_undo.clear();
		m_redo.clear();
		++m_seq;
		const QByteArray snapshot = snapshotPayload();
		broadcast( mSnapshot, snapshot );
		status( QString( "restored the last agreed state (%1 objects changed)" ).arg( targets.size() ) );
	}

	// ------------------------------------------------------------ lifecycle

	void sessionBegin(){
		m_lastAutosave = m_lastCheck = m_lastPing = m_lastScanFallback = m_clock.elapsed();
		m_changedSinceAutosave = false;
		if ( m_renderer.m_shader == 0 ) {
			m_renderer.m_shader = GlobalShaderCache().capture( "$PIVOT" );
		}
		if ( !m_renderer.m_attached ) {
			GlobalShaderCache().attachRenderable( m_renderer );
			m_renderer.m_attached = true;
		}
		m_tick.start();
		scheduleSelectionSync();
	}

	void leave( const QString& why ){
		const Role role = m_role;
		const bool wasJoined = m_role == eHost || m_joined;
		m_role = eNone;
		m_tick.stop();
		m_flushTimer.stop();
		m_selTimer.stop();
		if ( m_sock != 0 ) {
			QTcpSocket* sock = m_sock;
			m_sock = 0;
			sock->disconnect( &m_ctx );
			sock->abort();
			sock->deleteLater();
		}
		for ( auto& conn : m_conns )
		{
			if ( !conn->dead ) {
				conn->dead = true;
				conn->sock->disconnect( &m_ctx );
				conn->sock->disconnectFromHost();
				conn->sock->deleteLater();
			}
		}
		m_conns.clear();
		if ( m_server != 0 ) {
			m_server->close();
			m_server->deleteLater();
			m_server = 0;
		}
		if ( role == eNone ) {
			return;
		}
		if ( wasJoined && sceneReady() && !m_selfMapChange ) {
			m_role = role; // sessionDir() etc. still want the session context
			autosaveNow( "disconnect" );
			m_role = eNone;
			GlobalUndoSystem().clear();
		}
		clearState();
		m_buf.clear();
		if ( sceneReady() ) {
			SceneChangeNotify();
		}
		if ( !why.isEmpty() ) {
			status( QString( "session ended: %1" ).arg( why ) );
			if ( role == eClient && MainFrame_getWindow() != 0 && qEnvironmentVariableIsEmpty( "MULTIRADIANT_SCRIPT" ) ) {
				QMessageBox* box = new QMessageBox( QMessageBox::Warning, "MultiRadiant",
				                                    QString( "Co-op session ended: %1\n\nYour copy of the map is still open and was autosaved. "
				                                             "Join again to continue; the host's version of the map will replace yours." ).arg( why ),
				                                    QMessageBox::Ok, MainFrame_getWindow() );
				box->setAttribute( Qt::WA_DeleteOnClose );
				box->setModal( false );
				box->show();
			}
		}
		else
		{
			status( "session ended" );
		}
	}

	/// "Save as" swaps every scene node for a clone: remember which id sits where, rebind afterwards
	std::vector<NetId> m_renameOrder;
	template<typename Functor>
	void forEachSyncable( Functor functor ){
		forEachChild( GlobalSceneGraph().root(), [&]( scene::Node& entity ){
			if ( Node_getEntity( entity ) == 0 ) {
				return;
			}
			functor( entity );
			forEachChild( entity, [&]( scene::Node& child ){
				if ( Node_isPrimitive( child ) ) {
					functor( child );
				}
			} );
		} );
	}
	void mapRenameBegin(){
		m_renameOrder.clear();
		if ( !active() || !sceneReady() ) {
			return;
		}
		flushLocal();
		forEachSyncable( [&]( scene::Node& node ){
			const auto it = m_idOf.find( &node );
			m_renameOrder.push_back( it != m_idOf.end() ? it->second : 0 );
		} );
		m_selfMapChange = true;
	}
	void mapRenameEnd(){
		if ( !m_selfMapChange ) {
			return;
		}
		m_selfMapChange = false;
		if ( !active() || !sceneReady() ) {
			return;
		}
		std::vector<scene::Node*> nodes;
		forEachSyncable( [&]( scene::Node& node ){ nodes.push_back( &node ); } );
		m_dirty.clear();
		if ( nodes.size() == m_renameOrder.size() ) {
			for ( std::size_t i = 0; i < nodes.size(); ++i )
			{
				if ( Shadow* s = find( m_renameOrder[i] ) ) {
					setNode( *s, m_renameOrder[i], nodes[i] );
					s->attached = true;
				}
			}
			m_touched = true;
			scheduleFlush();
			scheduleSelectionSync();
		}
		else if ( m_role == eHost ) {
			rebuildFromScene();
			m_haveAgreed = false;
			++m_seq;
			broadcast( mSnapshot, snapshotPayload() );
		}
		else
		{
			leave( "the map was reorganised while saving; join again to continue" );
		}
		m_renameOrder.clear();
	}

	void mapValidChanged(){
		if ( m_selfMapChange || !active() ) {
			return;
		}
		if ( !Map_Valid( g_map ) ) {
			// the scene is going away; never keep references into it
			if ( m_role == eClient ) {
				m_selfMapChange = true;
				leave( "you closed the shared map" );
				m_selfMapChange = false;
			}
			else
			{
				clearShadows();
				m_undo.clear();
				m_redo.clear();
				m_locks.clear();
				m_sentSelection.clear();
			}
			return;
		}
		if ( m_role == eHost ) {
			QTimer::singleShot( 0, &m_ctx, [this](){
				if ( m_role != eHost || !sceneReady() ) {
					return;
				}
				Map_FindOrInsertWorldspawn( g_map );
				rebuildFromScene();
				GlobalUndoSystem().clear();
				m_haveAgreed = false;
				++m_seq;
				broadcast( mSnapshot, snapshotPayload() );
				status( QString( "host opened another map: resent to everybody (%1 objects)" ).arg( m_count ) );
			} );
		}
	}

	void tick(){
		if ( !active() ) {
			return;
		}
		const qint64 now = m_clock.elapsed();
		if ( m_opDepth != 0 ) {
			// an operation that never reported its end must not block syncing forever
			if ( QGuiApplication::mouseButtons() != Qt::NoButton || QApplication::activeModalWidget() != 0 ) {
				m_opSince = now;
			}
			else if ( now - m_opSince > 2000 ) {
				m_opDepth = 0;
			}
		}
		if ( m_role == eHost || m_joined ) {
			sendPresence();
			if ( ( m_touched || !m_dirty.empty() || !m_commands.isEmpty() ) && m_opDepth == 0 && now - m_lastScanFallback > 500 ) {
				m_lastScanFallback = now;
				flushLocal();
			}
			if ( m_changedSinceAutosave && now - m_lastAutosave > qint64( std::max( 5, g_mrAutosaveSeconds ) ) * 1000 ) {
				autosaveNow( "autosave" );
			}
			if ( m_syncedPending && now - m_lastSyncedSave > 60000 && m_syncedSeq == m_seq && !m_touched && m_pendingOps.empty() ) {
				saveSynced(); // the agreed state is still the current one: write the checkpoint we skipped
			}
		}
		if ( now - m_lastPing > 2000 ) {
			m_lastPing = now;
			if ( m_role == eHost ) {
				broadcast( mPing, QByteArray() );
				for ( auto& conn : m_conns )
				{
					if ( !conn->dead && conn->lastSeen.elapsed() > 20000 ) {
						hostDrop( conn.get(), "timed out" );
					}
				}
			}
			else
			{
				sendToHost( mPing, QByteArray() );
				if ( m_sock != 0 && m_sock->state() == QAbstractSocket::ConnectedState && m_lastHeard.elapsed() > 20000 ) {
					leave( "the host stopped responding" );
					return;
				}
			}
		}
		if ( m_role == eHost && now - m_lastCheck > 10000 ) {
			m_lastCheck = now;
			if ( m_agreedSeq != m_seq ) {
				hostSendCheck( false );
			}
		}
	}

	// ------------------------------------------------------------ user commands

	void claimSelection(){
		if ( !active() ) {
			status( "not in a session" );
			return;
		}
		if ( GlobalSelectionSystem().countSelected() == 0 ) {
			status( "select something first: the claim covers the bounds of the selection" );
			return;
		}
		const Box box = box_from_aabb( GlobalSelectionSystem().getBoundsSelected() );
		if ( m_role == eHost ) {
			hostAddClaim( m_myId, box );
		}
		else
		{
			Out out;
			out.s << true << box;
			sendToHost( mClaimReq, out.data );
		}
	}
	void releaseClaims(){
		if ( !active() ) {
			status( "not in a session" );
			return;
		}
		if ( m_role == eHost ) {
			hostRemoveClaim( m_myId, 0 );
		}
		else
		{
			Out out;
			out.s << false << quint32( 0 );
			sendToHost( mClaimReq, out.data );
		}
	}
	void toggleManualTexturing(){
		if ( !active() ) {
			status( "not in a session" );
			return;
		}
		flushLocal();
		std::vector<NetId> ids;
		bool allSet = true;
		class Collect final : public SelectionSystem::Visitor
		{
			Session& m_session;
			std::vector<NetId>& m_ids;
			bool& m_allSet;
		public:
			Collect( Session& session, std::vector<NetId>& ids, bool& allSet ) : m_session( session ), m_ids( ids ), m_allSet( allSet ){
			}
			void add( scene::Node& node ) const {
				NetId id = 0;
				Shadow* s = m_session.findByNode( &node, &id );
				if ( s != 0 && s->st.kind != kEntity ) {
					m_ids.push_back( id );
					m_allSet &= ( s->flags & FLAG_MANUAL_TEXTURING ) != 0;
				}
			}
			void visit( scene::Instance& instance ) const override {
				scene::Node& node = instance.path().top();
				add( node );
				if ( Node_getEntity( node ) != 0 ) {
					forEachChild( node, [&]( scene::Node& child ){ add( child ); } );
				}
			}
		};
		GlobalSelectionSystem().foreachSelected( Collect( *this, ids, allSet ) );
		if ( ids.empty() ) {
			status( "select brushes or patches first" );
			return;
		}
		const bool on = !allSet;
		if ( m_role == eHost ) {
			hostSetFlags( ids, FLAG_MANUAL_TEXTURING, on );
		}
		else
		{
			for ( NetId id : ids )
			{
				if ( Shadow* s = find( id ) ) {
					s->flags = on ? ( s->flags | FLAG_MANUAL_TEXTURING ) : ( s->flags & ~FLAG_MANUAL_TEXTURING );
				}
			}
			Out out;
			out.s << ids << quint8( FLAG_MANUAL_TEXTURING ) << on;
			sendToHost( mFlagReq, out.data );
		}
		status( QString( "Manual Texturing Only %1 for %2 object(s)" ).arg( on ? "ON" : "OFF" ).arg( ids.size() ) );
	}
	void selectManualTexturing(){
		if ( !active() || !sceneReady() ) {
			return;
		}
		GlobalSelectionSystem().setSelectedAll( false );
		int count = 0;
		for ( auto& [id, s] : m_shadow )
		{
			if ( ( s.flags & FLAG_MANUAL_TEXTURING ) && s.node != 0 && s.attached ) {
				nodeSetSelected( *s.node, true );
				++count;
			}
		}
		status( QString( "%1 object(s) are Manual Texturing Only" ).arg( count ) );
	}
	void gotoPeer(){
		if ( !active() || g_pParentWnd == 0 ) {
			return;
		}
		static quint32 last = 0;
		const PeerInfo* pick = 0;
		for ( const auto& [id, info] : m_peers )
		{
			if ( info.hasCamera && ( pick == 0 || ( id > last && last != 0 ) ) ) {
				pick = &info;
				if ( id > last ) {
					last = id;
					break;
				}
			}
		}
		if ( pick == 0 ) {
			status( "nobody else's camera is known yet" );
			last = 0;
			return;
		}
		if ( pick == &m_peers.rbegin()->second ) {
			last = 0;
		}
		CamWnd& camwnd = *g_pParentWnd->GetCamWnd();
		Camera_setOrigin( camwnd, Vector3( pick->camOrigin[0], pick->camOrigin[1], pick->camOrigin[2] ) );
		Camera_setAngles( camwnd, Vector3( pick->camAngles[0], pick->camAngles[1], pick->camAngles[2] ) );
		status( QString( "at %1's camera" ).arg( pick->name ) );
	}
	QString info(){
		if ( !active() ) {
			return "Not in a co-op session.";
		}
		QString text = QString( "%1 as \"%2\"\n%3 objects in the shared map\n" )
		               .arg( m_role == eHost ? QString( "Hosting on port %1" ).arg( m_server != 0 ? m_server->serverPort() : 0 ) : QString( "Joined" ) )
		               .arg( g_mrName.c_str() ).arg( m_count );
		text += QString( "Mappers: you" );
		for ( const auto& [id, peerInfo] : m_peers ) text += ", " + peerInfo.name;
		text += "\n";
		for ( const auto& [peer, ids] : m_locks )
		{
			if ( !ids.empty() ) {
				text += QString( "%1 has %2 object(s) selected\n" ).arg( peerName( peer ) ).arg( ids.size() );
			}
		}
		for ( const Claim& claim : m_claims )
		{
			text += QString( "Region claim by %1: (%2 %3 %4) - (%5 %6 %7)\n" ).arg( peerName( claim.owner ) )
			        .arg( claim.box.mn[0] ).arg( claim.box.mn[1] ).arg( claim.box.mn[2] ).arg( claim.box.mx[0] ).arg( claim.box.mx[1] ).arg( claim.box.mx[2] );
		}
		text += QString( "Autosaves + agreed checkpoint: %1\n" ).arg( sessionDir() );
		return text;
	}

	/// test/debug: stable textual summary of the synced state
	void dump( const QString& path ){
		flushLocal();
		std::vector<std::pair<NetId, QString>> lines;
		for ( const auto& [id, s] : m_shadow )
		{
			if ( s.st.exists ) {
				lines.emplace_back( id, QString( "%1 kind=%2 parent=%3 text=%4 flags=%5" ).arg( id ).arg( s.st.kind ).arg( s.st.parent )
				                    .arg( fnv1a( s.st.text.constData(), s.st.text.size() ) ).arg( s.flags ) );
			}
		}
		std::sort( lines.begin(), lines.end() );
		QFile file( path );
		if ( file.open( QIODevice::WriteOnly | QIODevice::Text ) ) {
			file.write( QString( "count=%1 hash=%2\n" ).arg( m_count ).arg( m_hash ).toUtf8() );
			for ( const auto& [id, line] : lines ) file.write( ( line + "\n" ).toUtf8() );
			for ( const auto& [peer, ids] : m_locks ) file.write( QString( "locks peer=%1 n=%2\n" ).arg( peer ).arg( ids.size() ).toUtf8() );
			for ( const Claim& claim : m_claims ) file.write( QString( "claim owner=%1\n" ).arg( claim.owner ).toUtf8() );
		}
	}
};

void PeerRenderer::build() const {
	m_lines.clear();
	if ( g_session == 0 ) {
		return;
	}
	for ( const Claim& claim : g_session->m_claims )
	{
		const Colour4b colour = peerColour( claim.owner, claim.owner == g_session->m_myId ? 255 : 150 );
		addBox( claim.box, colour, 0 );
		// a cross on the floor so claims read differently from selections
		addLine( Vector3( claim.box.mn[0], claim.box.mn[1], claim.box.mn[2] ), Vector3( claim.box.mx[0], claim.box.mx[1], claim.box.mn[2] ), colour );
		addLine( Vector3( claim.box.mx[0], claim.box.mn[1], claim.box.mn[2] ), Vector3( claim.box.mn[0], claim.box.mx[1], claim.box.mn[2] ), colour );
	}
	for ( const auto& [id, info] : g_session->m_peers )
	{
		const Colour4b colour = peerColour( id );
		for ( const Box& box : info.boxes ) addBox( box, colour, 1 );
		if ( info.hasCamera ) {
			const Vector3 origin( info.camOrigin[0], info.camOrigin[1], info.camOrigin[2] );
			const float pitch = degrees_to_radians( info.camAngles[0] );
			const float yaw = degrees_to_radians( info.camAngles[1] );
			const Vector3 forward( cos( pitch ) * cos( yaw ), cos( pitch ) * sin( yaw ), sin( pitch ) );
			const Vector3 right( sin( yaw ), -cos( yaw ), 0 );
			const Vector3 up = vector3_cross( right, forward );
			const Vector3 tip = origin + forward * 48.f;
			const Vector3 corners[4] = {
				tip + right * 20.f + up * 14.f, tip - right * 20.f + up * 14.f,
				tip - right * 20.f - up * 14.f, tip + right * 20.f - up * 14.f,
			};
			for ( int i = 0; i < 4; ++i )
			{
				addLine( origin, corners[i], colour );
				addLine( corners[i], corners[( i + 1 ) % 4], colour );
			}
			Box head;
			head.valid = true;
			for ( int i = 0; i < 3; ++i )
			{
				head.mn[i] = origin[i] - 6;
				head.mx[i] = origin[i] + 6;
			}
			addBox( head, colour, 0 );
		}
	}
}

// ---------------------------------------------------------------- dialogs + commands

bool sessionDialog( bool host, QString& address, int& port, QString& password ){
	QDialog dialog( MainFrame_getWindow(), Qt::Dialog | Qt::WindowCloseButtonHint );
	dialog.setWindowTitle( host ? "MultiRadiant: host a co-op session" : "MultiRadiant: join a co-op session" );
	QFormLayout* form = new QFormLayout( &dialog );
	QLineEdit* name = new QLineEdit( g_mrName.c_str() );
	name->setMaxLength( 32 );
	form->addRow( "Your name", name );
	QLineEdit* addressEdit = 0;
	QSpinBox* portSpin = 0;
	if ( host ) {
		portSpin = new QSpinBox;
		portSpin->setRange( 1024, 65535 );
		portSpin->setValue( g_mrPort );
		form->addRow( "Port (TCP, forward it or use a VPN)", portSpin );
	}
	else
	{
		addressEdit = new QLineEdit( g_mrLastAddress.c_str() );
		addressEdit->setPlaceholderText( QString( "host address, e.g. 203.0.113.5 or 203.0.113.5:%1" ).arg( c_defaultPort ) );
		addressEdit->setMinimumWidth( 320 );
		form->addRow( "Host address[:port]", addressEdit );
	}
	QLineEdit* passwordEdit = new QLineEdit;
	passwordEdit->setEchoMode( QLineEdit::Password );
	form->addRow( host ? "Password (optional)" : "Password (if the host set one)", passwordEdit );
	QDialogButtonBox* buttons = new QDialogButtonBox( QDialogButtonBox::Ok | QDialogButtonBox::Cancel );
	form->addRow( buttons );
	QObject::connect( buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept );
	QObject::connect( buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject );
	if ( dialog.exec() != QDialog::Accepted ) {
		return false;
	}
	const QString trimmed = name->text().trimmed();
	g_mrName = trimmed.isEmpty() ? "mapper" : trimmed.toUtf8().constData();
	password = passwordEdit->text();
	if ( host ) {
		port = g_mrPort = portSpin->value();
	}
	else
	{
		QString text = addressEdit->text().trimmed();
		g_mrLastAddress = text.toUtf8().constData();
		port = c_defaultPort;
		const int colon = text.lastIndexOf( ':' );
		if ( colon > 0 && text.count( ':' ) == 1 ) {
			port = text.mid( colon + 1 ).toInt();
			text = text.left( colon );
		}
		address = text;
		if ( address.isEmpty() || port <= 0 ) {
			return false;
		}
	}
	return true;
}

void MultiRadiant_host(){
	QString address, password;
	int port;
	if ( !sessionDialog( true, address, port, password ) ) {
		return;
	}
	if ( !g_session->startHost( port, password ) ) {
		QMessageBox::warning( MainFrame_getWindow(), "MultiRadiant", QString( "Could not start hosting on port %1. Is it in use?" ).arg( port ) );
	}
}
void MultiRadiant_join(){
	QString address, password;
	int port;
	if ( !sessionDialog( false, address, port, password ) ) {
		return;
	}
	if ( !ConfirmModified( "Join co-op session" ) ) {
		return;
	}
	g_session->join( address, port, password );
}
void MultiRadiant_leave(){
	if ( g_session->active() ) {
		g_session->leave( QString() );
	}
}
void MultiRadiant_info(){
	QMessageBox::information( MainFrame_getWindow(), "MultiRadiant", g_session->info() );
}
void MultiRadiant_claim(){
	g_session->claimSelection();
}
void MultiRadiant_release(){
	g_session->releaseClaims();
}
void MultiRadiant_manualTexturing(){
	g_session->toggleManualTexturing();
}
void MultiRadiant_selectManualTexturing(){
	g_session->selectManualTexturing();
}
void MultiRadiant_gotoPeer(){
	g_session->gotoPeer();
}
void MultiRadiant_verify(){
	if ( g_session->m_role == Session::eHost ) {
		g_session->m_agreedSeq = ~0u;
		g_session->hostSendCheck( true );
		g_session->status( "verifying the map with everybody..." );
	}
	else
	{
		g_session->status( "only the host can start a verification (it also runs by itself every 10 seconds)" );
	}
}
void MultiRadiant_restore(){
	if ( g_session->m_role == Session::eHost
	     && QMessageBox::question( MainFrame_getWindow(), "MultiRadiant",
	                               "Throw away everything changed since the last state all mappers agreed on, for everybody?\n"
	                               "(The current map is autosaved first.)" ) != QMessageBox::Yes ) {
		return;
	}
	g_session->restoreAgreed();
}

void MultiRadiant_selectionChanged( const Selectable& selectable ){
	if ( g_session != 0 && g_session->active() ) {
		g_session->scheduleSelectionSync();
	}
}
void MultiRadiant_mapValidChanged(){
	if ( g_session != 0 ) {
		g_session->mapValidChanged();
	}
}

// ---------------------------------------------------------------- scripted automation (tests)

class Script
{
	QStringList m_lines;
	int m_index = 0;
public:
	bool load( const QString& path ){
		QFile file( path );
		if ( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) {
			return false;
		}
		m_lines = QString::fromUtf8( file.readAll() ).split( '\n' );
		return true;
	}
	void next( int delay ){
		QTimer::singleShot( delay, &g_session->m_ctx, [this](){ run(); } );
	}
	static void selectBox( const Box& box, bool select ){
		class Walker final : public scene::Graph::Walker
		{
			const Box& m_box;
			bool m_select;
		public:
			Walker( const Box& box, bool select ) : m_box( box ), m_select( select ){
			}
			bool pre( const scene::Path& path, scene::Instance& instance ) const override {
				scene::Node& node = path.top();
				Entity* entity = Node_getEntity( node );
				if ( Node_isPrimitive( node ) || ( entity != 0 && !entity->isContainer() ) ) {
					const Box b = box_from_aabb( instance.worldAABB() );
					bool inside = b.valid;
					for ( int i = 0; i < 3 && inside; ++i )
					{
						inside = b.mn[i] >= m_box.mn[i] && b.mx[i] <= m_box.mx[i];
					}
					if ( inside ) {
						Instance_setSelected( instance, m_select );
					}
				}
				return true;
			}
		};
		GlobalSceneGraph().traverse( Walker( box, select ) );
	}
	/// what is really in the scene (not the shadow): bounds + map text of every primitive, key/values of every entity
	static void dumpScene( const QString& path ){
		QStringList lines;
		forEachChild( GlobalSceneGraph().root(), [&]( scene::Node& entityNode ){
			Entity* entity = Node_getEntity( entityNode );
			if ( entity == 0 ) {
				return;
			}
			KeyValues kv;
			bool container;
			entityText_parse( entityText( *entity ), container, kv );
			QString keys;
			for ( const auto& [key, value] : kv ) keys += QString( " %1=%2" ).arg( QString( key ), QString( value ) );
			const QString classname = entity->getClassName();
			lines << QString( "E %1 |%2" ).arg( classname, keys );
			forEachChild( entityNode, [&]( scene::Node& child ){
				if ( !Node_isPrimitive( child ) ) {
					return;
				}
				const Box b = nodeBox( child );
				lines << QString( "P %1 | %2 %3 %4 %5 %6 %7 | %8" ).arg( classname ).arg( b.mn[0] ).arg( b.mn[1] ).arg( b.mn[2] ).arg( b.mx[0] ).arg( b.mx[1] ).arg( b.mx[2] )
				         .arg( QString( exportPrimitive( child ) ).replace( '\n', ' ' ) );
			} );
		} );
		lines.sort();
		QFile file( path );
		if ( file.open( QIODevice::WriteOnly | QIODevice::Text ) ) {
			file.write( lines.join( '\n' ).toUtf8() );
		}
	}
	void run(){
		while ( m_index < m_lines.size() )
		{
			const QString line = m_lines[m_index++].trimmed();
			if ( line.isEmpty() || line.startsWith( '#' ) ) {
				continue;
			}
			const QStringList a = line.split( ' ', Qt::SkipEmptyParts );
			const QString cmd = a[0];
			globalOutputStream() << "[multiradiant script] " << line.toUtf8().constData() << '\n';
			if ( cmd == "wait" ) {
				next( a.value( 1 ).toInt() );
				return;
			}
			else if ( cmd == "waitfile" ) {
				if ( !QFile::exists( a.value( 1 ) ) ) {
					--m_index;
					next( 50 );
					return;
				}
			}
			else if ( cmd == "touch" ) {
				QFile file( a.value( 1 ) );
				file.open( QIODevice::WriteOnly );
			}
			else if ( cmd == "dumpscene" ) {
				dumpScene( a.value( 1 ) );
			}
			else if ( cmd == "name" ) {
				g_mrName = a.value( 1 ).toUtf8().constData();
			}
			else if ( cmd == "host" ) {
				g_session->startHost( a.value( 1 ).toInt(), a.value( 2 ) );
			}
			else if ( cmd == "join" ) {
				g_session->join( a.value( 1 ), a.value( 2 ).toInt(), a.value( 3 ) );
			}
			else if ( cmd == "leave" ) {
				g_session->leave( QString() );
			}
			else if ( cmd == "open" ) {
				Map_Free();
				Map_LoadFile( a.value( 1 ).toUtf8().constData() );
			}
			else if ( cmd == "paste" ) {
				TextFileInputStream in( a.value( 1 ).toUtf8().constData() );
				if ( !in.failed() ) {
					UndoableCommand undo( "paste" );
					GlobalSelectionSystem().setSelectedAll( false );
					Map_ImportSelected( in, Map_getFormat( g_map ) );
				}
			}
			else if ( cmd == "cmd" ) {
				GlobalCommands_find( a.value( 1 ).toUtf8().constData() ).m_callback();
			}
			else if ( cmd == "deselect" ) {
				GlobalSelectionSystem().setSelectedAll( false );
			}
			else if ( cmd == "selectbox" || cmd == "deselectbox" ) {
				Box box;
				box.valid = true;
				for ( int i = 0; i < 3; ++i )
				{
					box.mn[i] = a.value( 1 + i ).toFloat();
					box.mx[i] = a.value( 4 + i ).toFloat();
				}
				selectBox( box, cmd == "selectbox" );
			}
			else if ( cmd == "move" ) {
				UndoableCommand undo( "scriptMove" );
				GlobalSelectionSystem().translateSelected( Vector3( a.value( 1 ).toFloat(), a.value( 2 ).toFloat(), a.value( 3 ).toFloat() ) );
			}
			else if ( cmd == "setkey" ) {
				UndoableCommand undo( "scriptSetKey" );
				Scene_EntitySetKeyValue_Selected( a.value( 1 ).toUtf8().constData(), a.value( 2 ).toUtf8().constData() );
			}
			else if ( cmd == "setclass" ) {
				Scene_EntitySetClassname_Selected( a.value( 1 ).toUtf8().constData() );
			}
			else if ( cmd == "delete" ) {
				deleteSelection();
			}
			else if ( cmd == "shader" ) {
				Select_SetShader_Undo( a.value( 1 ).toUtf8().constData() );
			}
			else if ( cmd == "findreplace" ) {
				FindReplaceTextures( a.value( 1 ).toUtf8().constData(), a.value( 2 ).toUtf8().constData(), false );
			}
			else if ( cmd == "undo" ) {
				GlobalUndoSystem().undo();
			}
			else if ( cmd == "redo" ) {
				GlobalUndoSystem().redo();
			}
			else if ( cmd == "claim" ) {
				g_session->claimSelection();
			}
			else if ( cmd == "release" ) {
				g_session->releaseClaims();
			}
			else if ( cmd == "manual" ) {
				g_session->toggleManualTexturing();
			}
			else if ( cmd == "verify" ) {
				MultiRadiant_verify();
			}
			else if ( cmd == "restore" ) {
				g_session->restoreAgreed();
			}
			else if ( cmd == "sendbuilds" ) {
				SendBuilds_configure( a.value( 1 ).toUtf8().constData(), a.value( 2 ).toUtf8().constData(), a.value( 3 ).toUtf8().constData(), a.value( 4 ).toUtf8().constData() );
			}
			else if ( cmd == "build" ) {
				RunBSP( a.value( 1 ).toUInt() );
			}
			else if ( cmd == "saveas" ) {
				Map_Rename( a.value( 1 ).toUtf8().constData() );
				Map_Save();
			}
			else if ( cmd == "save" ) {
				Map_SaveFile( a.value( 1 ).toUtf8().constData() );
			}
			else if ( cmd == "dump" ) {
				g_session->dump( a.value( 1 ) );
			}
			else if ( cmd == "quit" ) {
				g_session->leave( QString() );
				Map_SetModified( g_map, false );
				QCoreApplication::quit();
				return;
			}
			else
			{
				globalErrorStream() << "[multiradiant script] unknown command " << cmd.toUtf8().constData() << '\n';
			}
		}
	}
};
Script g_script;

} // namespace

// ---------------------------------------------------------------- public interface

bool MultiRadiant_active(){
	return g_session != 0 && g_session->active();
}

void MultiRadiant_undoableSaved( Undoable* undoable ){
	Session* s = g_session;
	if ( s != 0 && s->m_role != Session::eNone && s->m_applying == 0 ) {
		s->m_dirty.insert( undoable );
		s->m_touched = true;
	}
}
void MultiRadiant_operationStarted(){
	if ( g_session != 0 && g_session->active() ) {
		++g_session->m_opDepth;
		g_session->m_opSince = g_session->m_clock.elapsed();
	}
}
void MultiRadiant_operationFinished( const char* command ){
	Session* s = g_session;
	if ( s != 0 && s->active() ) {
		s->m_opDepth = 0;
		if ( s->m_applying == 0 ) {
			s->m_commands += command;
			s->m_commands += '\n';
			s->m_touched = true;
			s->scheduleFlush();
		}
	}
}
void MultiRadiant_undo(){
	g_session->undoRedo( false );
}
void MultiRadiant_redo(){
	g_session->undoRedo( true );
}

void MultiRadiant_construct(){
	g_session = new Session;
	SendBuilds_construct();

	GlobalPreferenceSystem().registerPreference( "MultiRadiantName", CopiedStringImportStringCaller( g_mrName ), CopiedStringExportStringCaller( g_mrName ) );
	GlobalPreferenceSystem().registerPreference( "MultiRadiantAddress", CopiedStringImportStringCaller( g_mrLastAddress ), CopiedStringExportStringCaller( g_mrLastAddress ) );
	GlobalPreferenceSystem().registerPreference( "MultiRadiantPort", IntImportStringCaller( g_mrPort ), IntExportStringCaller( g_mrPort ) );
	GlobalPreferenceSystem().registerPreference( "MultiRadiantAutosaveSeconds", IntImportStringCaller( g_mrAutosaveSeconds ), IntExportStringCaller( g_mrAutosaveSeconds ) );
	GlobalPreferenceSystem().registerPreference( "MultiRadiantAutosaveKeep", IntImportStringCaller( g_mrAutosaveKeep ), IntExportStringCaller( g_mrAutosaveKeep ) );

	GlobalCommands_insert( "MultiRadiantHost", makeCallbackF( MultiRadiant_host ) );
	GlobalCommands_insert( "MultiRadiantJoin", makeCallbackF( MultiRadiant_join ) );
	GlobalCommands_insert( "MultiRadiantLeave", makeCallbackF( MultiRadiant_leave ) );
	GlobalCommands_insert( "MultiRadiantInfo", makeCallbackF( MultiRadiant_info ) );
	GlobalCommands_insert( "MultiRadiantClaim", makeCallbackF( MultiRadiant_claim ) );
	GlobalCommands_insert( "MultiRadiantRelease", makeCallbackF( MultiRadiant_release ) );
	GlobalCommands_insert( "MultiRadiantManualTexturing", makeCallbackF( MultiRadiant_manualTexturing ) );
	GlobalCommands_insert( "MultiRadiantSelectManualTexturing", makeCallbackF( MultiRadiant_selectManualTexturing ) );
	GlobalCommands_insert( "MultiRadiantGotoPeer", makeCallbackF( MultiRadiant_gotoPeer ) );
	GlobalCommands_insert( "MultiRadiantVerify", makeCallbackF( MultiRadiant_verify ) );
	GlobalCommands_insert( "MultiRadiantRestore", makeCallbackF( MultiRadiant_restore ) );

	typedef FreeCaller<void(const Selectable&), MultiRadiant_selectionChanged> SelectionChangedCaller;
	GlobalSelectionSystem().addSelectionChangeCallback( SelectionChangedCaller() );
	typedef FreeCaller<void(), MultiRadiant_mapValidChanged> MapValidChangedCaller;
	Map_addValidCallback( g_map, MapValidChangedCaller() );
}

void MultiRadiant_destroy(){
	if ( g_session == 0 ) {
		return;
	}
	g_session->m_selfMapChange = true; // no autosave/dialogs on the way out
	g_session->leave( QString() );
	if ( g_session->m_renderer.m_attached ) {
		GlobalShaderCache().detachRenderable( g_session->m_renderer );
		g_session->m_renderer.m_attached = false;
	}
	if ( g_session->m_renderer.m_shader != 0 ) {
		GlobalShaderCache().release( "$PIVOT" );
		g_session->m_renderer.m_shader = 0;
	}
	delete g_session;
	g_session = 0;
}

void MultiRadiant_constructMenu( QMenuBar* menubar ){
	QMenu* menu = menubar->addMenu( "MultiRadiant" );
	create_menu_item_with_mnemonic( menu, "Host session...", "MultiRadiantHost" );
	create_menu_item_with_mnemonic( menu, "Join session...", "MultiRadiantJoin" );
	create_menu_item_with_mnemonic( menu, "Leave session", "MultiRadiantLeave" );
	create_menu_item_with_mnemonic( menu, "Session info...", "MultiRadiantInfo" );
	menu->addSeparator();
	create_menu_item_with_mnemonic( menu, "Claim region (bounds of selection)", "MultiRadiantClaim" );
	create_menu_item_with_mnemonic( menu, "Release my region claims", "MultiRadiantRelease" );
	menu->addSeparator();
	create_menu_item_with_mnemonic( menu, "Toggle Manual Texturing Only (selection)", "MultiRadiantManualTexturing" );
	create_menu_item_with_mnemonic( menu, "Select Manual Texturing Only objects", "MultiRadiantSelectManualTexturing" );
	menu->addSeparator();
	create_menu_item_with_mnemonic( menu, "Go to other mapper's camera", "MultiRadiantGotoPeer" );
	menu->addSeparator();
	create_menu_item_with_mnemonic( menu, "Verify map + save agreed checkpoint now (host)", "MultiRadiantVerify" );
	create_menu_item_with_mnemonic( menu, "Restore last agreed checkpoint (host)", "MultiRadiantRestore" );
	menu->addSeparator();
	create_menu_item_with_mnemonic( menu, "Send builds to...", "SendBuildsTo" );
	menu->addSeparator();
	{
		// ticking this makes the next start offer the settings import again (see portable_import_settings() in main.cpp)
		QAction* action = menu->addAction( "Ask to import settings from another Radiant on next start" );
		action->setCheckable( true );
		const QString marker = QString( SettingsPath_get() ) + "import_ask";
		action->setChecked( QFile::exists( marker ) );
		action->setEnabled( environment_is_portable() );
		QObject::connect( action, &QAction::toggled, action, [marker]( bool on ){
			if ( on ) {
				QFile file( marker );
				file.open( QIODevice::WriteOnly );
			}
			else
			{
				QFile::remove( marker );
			}
		} );
	}
}

void MultiRadiant_mapRenameBegin(){
	if ( g_session != 0 ) {
		g_session->mapRenameBegin();
	}
}
void MultiRadiant_mapRenameEnd(){
	if ( g_session != 0 ) {
		g_session->mapRenameEnd();
	}
}

void MultiRadiant_startup(){
	const QByteArray script = qgetenv( "MULTIRADIANT_SCRIPT" );
	if ( !script.isEmpty() && g_session != 0 ) {
		if ( g_script.load( QString::fromLocal8Bit( script ) ) ) {
			g_script.next( 500 );
		}
		else
		{
			globalErrorStream() << "[multiradiant] could not read script " << script.constData() << '\n';
		}
	}
}
