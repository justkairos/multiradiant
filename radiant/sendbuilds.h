/*
   multiradiant - "Send builds to...": upload compiled .bsp / .pk3 files to an FTP server after each build.

   This file is part of NetRadiant-Custom / GtkRadiant and is distributed
   under the same terms (GPL v2 or later). See the GPL file in the repo root.
 */

#pragma once

/// registers preferences + the SendBuildsTo command
void SendBuilds_construct();
void SendBuilds_showDialog();

// ---- hooks in the build code (qe3.cpp, watchbsp.cpp) ----
/// a build of \p mapname is about to be launched
void SendBuilds_buildStarted( const char* mapname );
/// shell line that tells us an unmonitored build script got to its end; nullptr when nothing is waiting for it
const char* SendBuilds_batchDoneCommand();
/// a monitored build ran all of its steps
void SendBuilds_buildFinished();

/// test aid: configure without the dialog
void SendBuilds_configure( const char* address, const char* directory, const char* user, const char* password );
