/*
   multiradiant - "Send builds to...": upload compiled .bsp / .pk3 files to an FTP server after each build.

   This file is part of NetRadiant-Custom / GtkRadiant and is distributed
   under the same terms (GPL v2 or later). See the GPL file in the repo root.

   How it knows a build is done:
   - monitored builds (q3map2 reporting back to Radiant): watchbsp.cpp calls SendBuilds_buildFinished()
     after the last step. A build that fails or times out never gets there, so nothing is sent.
   - unmonitored builds run as a detached script; a last line is appended to that script which writes
     a marker file, and a timer here waits for it.
   Only files written since the build started are sent: the map's .bsp and any .pk3 next to it,
   in the game folder or in the engine folder (q3map2 -pk3 / -repack write there).
 */

#include "sendbuilds.h"

#include "debugging/debugging.h"
#include "stream/stringstream.h"
#include "stringio.h"
#include "preferencesystem.h"
#include "commands.h"
#include "mainframe.h"
#include "qe3.h"

#include <QtNetwork/QTcpSocket>
#include <QtNetwork/QHostAddress>
#include <QThread>
#include <QTimer>
#include <QPointer>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QCheckBox>
#include <QLabel>
#include <QPushButton>

#include <vector>
#include <functional>
#include <memory>

namespace
{

bool g_sbEnabled = false;
bool g_sbMapsSubdir = true;
bool g_sbRemember = false;
CopiedString g_sbAddress;
CopiedString g_sbDirectory;
CopiedString g_sbUser;
CopiedString g_sbPasswordSaved; // only filled when "remember" is ticked; written to local.pref as is
QString g_sbPassword;           // this run

struct Target
{
	QString host;
	int port = 21;
	QString directory;
	QString user;
	QString password;
};

struct Item
{
	QString localPath;
	QString remoteSubdir; // below the target directory, may be empty
};

Target currentTarget(){
	Target t;
	QString address = QString( g_sbAddress.c_str() ).trimmed();
	address.remove( QRegularExpression( "^ftp://", QRegularExpression::CaseInsensitiveOption ) );
	const int colon = address.lastIndexOf( ':' );
	if ( colon > 0 && address.count( ':' ) == 1 ) {
		t.port = address.mid( colon + 1 ).toInt();
		address = address.left( colon );
	}
	t.host = address;
	t.directory = QString( g_sbDirectory.c_str() ).trimmed().replace( '\\', '/' );
	while ( t.directory.size() > 1 && t.directory.endsWith( '/' ) ) t.directory.chop( 1 );
	t.user = QString( g_sbUser.c_str() );
	t.password = !g_sbPassword.isEmpty() ? g_sbPassword : QString( g_sbPasswordSaved.c_str() );
	if ( t.user.isEmpty() ) {
		t.user = "anonymous";
	}
	return t;
}

void say( const QString& text ){
	globalOutputStream() << "[send builds] " << text.toUtf8().constData() << '\n';
	Sys_Status( ( QString( "Send builds: " ) + text ).toUtf8().constData() );
}

// ---------------------------------------------------------------- a small blocking FTP client (runs in a worker thread)

class Ftp
{
	QTcpSocket m_control;
	QString m_host;
	QString m_home;
	QByteArray m_buffer;
public:
	QString m_error;

	bool fail( const QString& error ){
		if ( m_error.isEmpty() ) {
			m_error = error;
		}
		return false;
	}
	/// reads one (possibly multi-line) reply; returns its code, 0 on timeout/disconnect
	int reply( QString* text = nullptr, int timeout = 30000 ){
		QString whole;
		for (;; )
		{
			int newline;
			while ( ( newline = m_buffer.indexOf( '\n' ) ) < 0 )
			{
				if ( !m_control.waitForReadyRead( timeout ) ) {
					fail( QString( "no answer from the server (%1)" ).arg( m_control.errorString() ) );
					return 0;
				}
				m_buffer += m_control.readAll();
			}
			const QString line = QString::fromUtf8( m_buffer.left( newline ) ).trimmed();
			m_buffer.remove( 0, newline + 1 );
			whole += line + "\n";
			if ( line.size() >= 4 && line[0].isDigit() && line[1].isDigit() && line[2].isDigit() && line[3] == ' ' ) {
				if ( text != nullptr ) {
					*text = whole.trimmed();
				}
				return line.left( 3 ).toInt();
			}
			if ( line.size() == 3 && line[0].isDigit() && line[1].isDigit() && line[2].isDigit() ) {
				if ( text != nullptr ) {
					*text = whole.trimmed();
				}
				return line.toInt();
			}
		}
	}
	int command( const QString& line, QString* text = nullptr ){
		m_control.write( ( line + "\r\n" ).toUtf8() );
		if ( !m_control.waitForBytesWritten( 30000 ) ) {
			fail( "connection lost" );
			return 0;
		}
		return reply( text );
	}

	bool login( const Target& target ){
		m_host = target.host;
		m_control.connectToHost( target.host, static_cast<quint16>( target.port ) );
		if ( !m_control.waitForConnected( 15000 ) ) {
			return fail( QString( "can't connect to %1 port %2: %3" ).arg( target.host ).arg( target.port ).arg( m_control.errorString() ) );
		}
		QString text;
		int code = reply( &text );
		if ( code != 220 ) {
			return fail( QString( "%1 does not answer like an FTP server: %2" ).arg( target.host, text ) );
		}
		code = command( "USER " + target.user, &text );
		if ( code == 331 ) {
			code = command( "PASS " + target.password, &text );
		}
		if ( code != 230 && code != 202 ) {
			return fail( QString( "login refused: %1" ).arg( text ) );
		}
		if ( command( "TYPE I", &text ) != 200 ) {
			return fail( QString( "server refused binary mode: %1" ).arg( text ) );
		}
		if ( command( "PWD", &text ) == 257 ) {
			const int a = text.indexOf( '"' );
			const int b = text.lastIndexOf( '"' );
			if ( a >= 0 && b > a ) {
				m_home = text.mid( a + 1, b - a - 1 ).replace( "\"\"", "\"" );
			}
		}
		return true;
	}
	bool goHome(){
		return m_home.isEmpty() || command( "CWD " + m_home ) == 250;
	}
	/// changes into \p directory (relative to the login directory unless it starts with /), optionally creating it
	bool changeDir( const QString& directory, bool create, bool* existed = nullptr ){
		if ( !goHome() ) {
			return fail( "can't return to the login directory" );
		}
		if ( existed != nullptr ) {
			*existed = true;
		}
		if ( directory.isEmpty() ) {
			return true;
		}
		QString text;
		if ( command( "CWD " + directory, &text ) == 250 ) {
			return true;
		}
		if ( existed != nullptr ) {
			*existed = false;
		}
		if ( !create ) {
			return fail( QString( "directory %1 does not exist on the server" ).arg( directory ) );
		}
		if ( !goHome() ) {
			return fail( "can't return to the login directory" );
		}
		if ( directory.startsWith( '/' ) && command( "CWD /", &text ) != 250 ) {
			return fail( QString( "can't enter / on the server: %1" ).arg( text ) );
		}
		for ( const QString& part : directory.split( '/', Qt::SkipEmptyParts ) )
		{
			if ( command( "CWD " + part ) == 250 ) {
				continue;
			}
			if ( m_control.state() != QAbstractSocket::ConnectedState ) {
				return false;
			}
			const int made = command( "MKD " + part, &text );
			if ( made != 257 || command( "CWD " + part, &text ) != 250 ) {
				return fail( QString( "can't create directory %1 on the server: %2" ).arg( part, text ) );
			}
		}
		return true;
	}
	/// uploads into the current directory under a temporary name, then renames, so the server never sees half a file
	bool store( const QString& localPath ){
		QFile file( localPath );
		if ( !file.open( QIODevice::ReadOnly ) ) {
			return fail( QString( "can't read %1" ).arg( localPath ) );
		}
		const QString name = QFileInfo( localPath ).fileName();
		const QString temp = name + ".part";
		QString text;
		if ( command( "PASV", &text ) != 227 ) {
			return fail( QString( "server refused passive mode: %1" ).arg( text ) );
		}
		const QRegularExpressionMatch match = QRegularExpression( "(\\d+),(\\d+),(\\d+),(\\d+),(\\d+),(\\d+)" ).match( text );
		if ( !match.hasMatch() ) {
			return fail( QString( "can't understand the server's passive mode answer: %1" ).arg( text ) );
		}
		const int dataPort = match.captured( 5 ).toInt() * 256 + match.captured( 6 ).toInt();
		QTcpSocket data;
		// the address in the answer is often a private one behind NAT: use the host we are already talking to
		data.connectToHost( m_control.peerAddress(), static_cast<quint16>( dataPort ) );
		if ( !data.waitForConnected( 15000 ) ) {
			return fail( QString( "can't open the data connection (port %1): %2" ).arg( dataPort ).arg( data.errorString() ) );
		}
		const int code = command( "STOR " + temp, &text );
		if ( code != 150 && code != 125 ) {
			return fail( QString( "server refused the upload of %1: %2" ).arg( name, text ) );
		}
		for (;; )
		{
			const QByteArray chunk = file.read( 256 * 1024 );
			if ( chunk.isEmpty() ) {
				break;
			}
			data.write( chunk );
			while ( data.bytesToWrite() > 0 )
			{
				if ( !data.waitForBytesWritten( 60000 ) ) {
					return fail( QString( "upload of %1 stalled: %2" ).arg( name, data.errorString() ) );
				}
			}
		}
		data.disconnectFromHost();
		if ( data.state() != QAbstractSocket::UnconnectedState ) {
			data.waitForDisconnected( 30000 );
		}
		const int done = reply( &text, 120000 );
		if ( done != 226 && done != 250 ) {
			return fail( QString( "upload of %1 failed: %2" ).arg( name, text ) );
		}
		for ( int attempt = 0; attempt < 2; ++attempt )
		{
			if ( command( "RNFR " + temp, &text ) == 350 && command( "RNTO " + name, &text ) == 250 ) {
				return true;
			}
			if ( attempt == 0 ) {
				command( "DELE " + name ); // some servers won't rename over an existing file
			}
		}
		return fail( QString( "uploaded %1 but could not rename it to %2: %3" ).arg( temp, name, text ) );
	}
	void quit(){
		if ( m_control.state() == QAbstractSocket::ConnectedState ) {
			m_control.write( "QUIT\r\n" );
			m_control.waitForBytesWritten( 3000 );
			m_control.disconnectFromHost();
		}
	}
};

inline QString joinDir( const QString& a, const QString& b ){
	if ( b.isEmpty() ) {
		return a;
	}
	if ( a.isEmpty() ) {
		return b;
	}
	return ( a.endsWith( '/' ) || b.startsWith( '/' ) ) ? a + b : a + "/" + b;
}

/// runs \p work in a thread and \p done( error ) back on the GUI thread
void runInThread( std::function<QString()> work, std::function<void( const QString& )> done ){
	QThread* thread = QThread::create( [work, done](){
		const QString error = work();
		QMetaObject::invokeMethod( qApp, [done, error](){ done( error ); }, Qt::QueuedConnection );
	} );
	QObject::connect( thread, &QThread::finished, thread, &QObject::deleteLater );
	thread->start();
}

// ---------------------------------------------------------------- build tracking

QObject* g_context = nullptr;
QTimer* g_markerTimer = nullptr;
QString g_mapPath;
QDateTime g_buildStart;
bool g_buildPending = false;
bool g_uploading = false;
bool g_uploadAgain = false;
CopiedString g_batchCommand;

QString markerPath(){
	return QString( SettingsPath_get() ) + "multiradiant_build_done";
}

std::vector<Item> collectBuiltFiles(){
	std::vector<Item> items;
	if ( g_mapPath.isEmpty() ) {
		return items;
	}
	const QDateTime since = g_buildStart.addSecs( -2 ); // file systems round timestamps
	const QFileInfo map( g_mapPath );
	const QFileInfo bsp( map.absolutePath() + "/" + map.completeBaseName() + ".bsp" );
	if ( bsp.exists() && bsp.lastModified() >= since ) {
		items.push_back( Item{ bsp.absoluteFilePath(), g_sbMapsSubdir ? QString( "maps" ) : QString() } );
	}
	QStringList dirs;
	dirs << map.absolutePath() << QFileInfo( map.absolutePath() ).absolutePath() << QString( EnginePath_get() );
	QStringList seen;
	for ( const QString& dir : dirs )
	{
		for ( const QFileInfo& pk3 : QDir( dir ).entryInfoList( QStringList() << "*.pk3", QDir::Files ) )
		{
			if ( pk3.lastModified() >= since && !seen.contains( pk3.canonicalFilePath() ) ) {
				seen << pk3.canonicalFilePath();
				items.push_back( Item{ pk3.absoluteFilePath(), QString() } );
			}
		}
	}
	return items;
}

void uploadBuiltFiles(){
	if ( !g_sbEnabled ) {
		return;
	}
	if ( g_uploading ) {
		g_uploadAgain = true;
		return;
	}
	const Target target = currentTarget();
	if ( target.host.isEmpty() ) {
		say( "no server set. MultiRadiant > Send builds to..." );
		return;
	}
	const std::vector<Item> items = collectBuiltFiles();
	if ( items.empty() ) {
		say( "the build wrote no new .bsp or .pk3, nothing to send" );
		return;
	}
	QStringList names;
	for ( const Item& item : items ) names << QFileInfo( item.localPath ).fileName();
	say( QString( "uploading %1 to %2..." ).arg( names.join( ", " ), target.host ) );
	g_uploading = true;
	runInThread( [target, items]() -> QString {
		Ftp ftp;
		if ( !ftp.login( target ) ) {
			return ftp.m_error;
		}
		for ( const Item& item : items )
		{
			if ( !ftp.changeDir( joinDir( target.directory, item.remoteSubdir ), true ) || !ftp.store( item.localPath ) ) {
				return ftp.m_error.isEmpty() ? QString( "connection lost" ) : ftp.m_error;
			}
		}
		ftp.quit();
		return QString();
	}, [names, target]( const QString& error ){
		g_uploading = false;
		if ( error.isEmpty() ) {
			say( QString( "sent %1 to %2" ).arg( names.join( ", " ), joinDir( target.host, target.directory ) ) );
		}
		else
		{
			globalErrorStream() << "[send builds] FAILED: " << error.toUtf8().constData() << '\n';
			Sys_Status( ( QString( "Send builds FAILED: " ) + error ).toUtf8().constData() );
		}
		if ( g_uploadAgain ) {
			g_uploadAgain = false;
			uploadBuiltFiles();
		}
	} );
}

void buildDone(){
	if ( !g_buildPending ) {
		return;
	}
	g_buildPending = false;
	if ( g_markerTimer != nullptr ) {
		g_markerTimer->stop();
	}
	QFile::remove( markerPath() );
	uploadBuiltFiles();
}

// ---------------------------------------------------------------- dialog

void SendBuilds_command(){
	SendBuilds_showDialog();
}

} // namespace

void SendBuilds_showDialog(){
	QDialog dialog( MainFrame_getWindow(), Qt::Dialog | Qt::WindowCloseButtonHint );
	dialog.setWindowTitle( "MultiRadiant: send builds to..." );
	QFormLayout* form = new QFormLayout( &dialog );

	QCheckBox* enabled = new QCheckBox( "Upload the .bsp / .pk3 to this server after every build" );
	enabled->setChecked( g_sbEnabled );
	form->addRow( enabled );
	QLineEdit* address = new QLineEdit( g_sbAddress.c_str() );
	address->setPlaceholderText( "IP or host name, e.g. 203.0.113.5 or 203.0.113.5:2121" );
	address->setMinimumWidth( 340 );
	form->addRow( "FTP server[:port]", address );
	QLineEdit* directory = new QLineEdit( g_sbDirectory.c_str() );
	directory->setPlaceholderText( "the game folder on the server, e.g. /baseq3 or defrag" );
	form->addRow( "Directory", directory );
	QLineEdit* user = new QLineEdit( g_sbUser.c_str() );
	form->addRow( "User name", user );
	QLineEdit* password = new QLineEdit( !g_sbPassword.isEmpty() ? g_sbPassword : QString( g_sbPasswordSaved.c_str() ) );
	password->setEchoMode( QLineEdit::Password );
	form->addRow( "Password", password );
	QCheckBox* remember = new QCheckBox( "Remember the password (stored unencrypted in this install's settings)" );
	remember->setChecked( g_sbRemember );
	form->addRow( remember );
	QCheckBox* mapsSubdir = new QCheckBox( "Put .bsp files in a maps/ subfolder of the directory (.pk3 files go in the directory itself)" );
	mapsSubdir->setChecked( g_sbMapsSubdir );
	form->addRow( mapsSubdir );

	QPushButton* test = new QPushButton( "Test connection" );
	QLabel* result = new QLabel( "FTP is not encrypted: the password and files travel in the clear." );
	result->setWordWrap( true );
	form->addRow( test, result );

	const auto readTarget = [=](){
		Target t;
		const CopiedString oldAddress = g_sbAddress, oldDirectory = g_sbDirectory, oldUser = g_sbUser;
		const QString oldPassword = g_sbPassword;
		g_sbAddress = address->text().toUtf8().constData();
		g_sbDirectory = directory->text().toUtf8().constData();
		g_sbUser = user->text().toUtf8().constData();
		g_sbPassword = password->text();
		t = currentTarget();
		g_sbAddress = oldAddress;
		g_sbDirectory = oldDirectory;
		g_sbUser = oldUser;
		g_sbPassword = oldPassword;
		t.password = password->text();
		return t;
	};
	QObject::connect( test, &QPushButton::clicked, &dialog, [=](){
		const Target target = readTarget();
		if ( target.host.isEmpty() ) {
			result->setText( "Enter the server address first." );
			return;
		}
		result->setText( "Connecting..." );
		test->setEnabled( false );
		const QPointer<QLabel> label( result );
		const QPointer<QPushButton> button( test );
		auto existed = std::make_shared<bool>( true );
		runInThread( [target, existed]() -> QString {
			Ftp ftp;
			if ( !ftp.login( target ) ) {
				return ftp.m_error;
			}
			bool there = true;
			ftp.changeDir( target.directory, false, &there );
			*existed = there;
			ftp.quit();
			return QString();
		}, [label, button, existed, target]( const QString& error ){
			if ( button ) {
				button->setEnabled( true );
			}
			if ( label ) {
				label->setText( !error.isEmpty() ? "FAILED: " + error
				                : *existed ? QString( "OK: logged in, directory found." )
				                : QString( "Logged in, but directory \"%1\" does not exist yet. It will be created on the first upload." ).arg( target.directory ) );
			}
		} );
	} );

	QDialogButtonBox* buttons = new QDialogButtonBox( QDialogButtonBox::Ok | QDialogButtonBox::Cancel );
	form->addRow( buttons );
	QObject::connect( buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept );
	QObject::connect( buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject );
	if ( dialog.exec() != QDialog::Accepted ) {
		return;
	}
	g_sbEnabled = enabled->isChecked();
	g_sbAddress = address->text().trimmed().toUtf8().constData();
	g_sbDirectory = directory->text().trimmed().toUtf8().constData();
	g_sbUser = user->text().trimmed().toUtf8().constData();
	g_sbPassword = password->text();
	g_sbRemember = remember->isChecked();
	g_sbPasswordSaved = g_sbRemember ? password->text().toUtf8().constData() : "";
	g_sbMapsSubdir = mapsSubdir->isChecked();
	say( g_sbEnabled ? QString( "on: builds go to %1" ).arg( joinDir( currentTarget().host, currentTarget().directory ) ) : QString( "off" ) );
}

void SendBuilds_configure( const char* address, const char* directory, const char* user, const char* password ){
	g_sbEnabled = !string_empty( address );
	g_sbAddress = address;
	g_sbDirectory = directory;
	g_sbUser = user;
	g_sbPassword = password;
}

void SendBuilds_buildStarted( const char* mapname ){
	g_buildPending = false;
	if ( g_markerTimer != nullptr ) {
		g_markerTimer->stop();
	}
	if ( !g_sbEnabled ) {
		return;
	}
	g_mapPath = mapname;
	g_buildStart = QDateTime::currentDateTime();
	g_buildPending = true;
	QFile::remove( markerPath() );
}

const char* SendBuilds_batchDoneCommand(){
	if ( !g_sbEnabled || !g_buildPending ) {
		return nullptr;
	}
	if ( g_markerTimer == nullptr ) {
		g_markerTimer = new QTimer( g_context );
		g_markerTimer->setInterval( 1000 );
		QObject::connect( g_markerTimer, &QTimer::timeout, g_context, [](){
			if ( QFile::exists( markerPath() ) ) {
				buildDone();
			}
			else if ( g_buildStart.secsTo( QDateTime::currentDateTime() ) > 24 * 3600 ) {
				g_buildPending = false;
				g_markerTimer->stop();
			}
		} );
	}
	g_markerTimer->start();
	g_batchCommand = ( QString( "echo done>\"%1\"" ).arg( QDir::toNativeSeparators( markerPath() ) ) ).toUtf8().constData();
	return g_batchCommand.c_str();
}

void SendBuilds_buildFinished(){
	buildDone();
}

void SendBuilds_construct(){
	g_context = new QObject( qApp );
	GlobalPreferenceSystem().registerPreference( "SendBuildsEnabled", BoolImportStringCaller( g_sbEnabled ), BoolExportStringCaller( g_sbEnabled ) );
	GlobalPreferenceSystem().registerPreference( "SendBuildsAddress", CopiedStringImportStringCaller( g_sbAddress ), CopiedStringExportStringCaller( g_sbAddress ) );
	GlobalPreferenceSystem().registerPreference( "SendBuildsDirectory", CopiedStringImportStringCaller( g_sbDirectory ), CopiedStringExportStringCaller( g_sbDirectory ) );
	GlobalPreferenceSystem().registerPreference( "SendBuildsUser", CopiedStringImportStringCaller( g_sbUser ), CopiedStringExportStringCaller( g_sbUser ) );
	GlobalPreferenceSystem().registerPreference( "SendBuildsPassword", CopiedStringImportStringCaller( g_sbPasswordSaved ), CopiedStringExportStringCaller( g_sbPasswordSaved ) );
	GlobalPreferenceSystem().registerPreference( "SendBuildsRemember", BoolImportStringCaller( g_sbRemember ), BoolExportStringCaller( g_sbRemember ) );
	GlobalPreferenceSystem().registerPreference( "SendBuildsMapsSubdir", BoolImportStringCaller( g_sbMapsSubdir ), BoolExportStringCaller( g_sbMapsSubdir ) );
	GlobalCommands_insert( "SendBuildsTo", makeCallbackF( SendBuilds_command ) );
}
