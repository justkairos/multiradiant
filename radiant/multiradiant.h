/*
   multiradiant - cooperative (networked) map editing for NetRadiant-Custom.

   This file is part of NetRadiant-Custom / GtkRadiant and is distributed
   under the same terms (GPL v2 or later). See the GPL file in the repo root.
 */

#pragma once

class Undoable;
class QMenuBar;

/// Registers commands + preferences. Call once after the main command system is up.
void MultiRadiant_construct();
/// Tears the session down. Call before the main window dies.
void MultiRadiant_destroy();
/// Adds the "MultiRadiant" menu.
void MultiRadiant_constructMenu( QMenuBar* menubar );
/// Called once the main window exists and the initial map is loaded (env-driven automation).
void MultiRadiant_startup();

/// True while hosting or connected to a co-op session.
bool MultiRadiant_active();

// ---- hooks around "save as", which replaces every scene node with a clone (radiant/map.cpp) ----
void MultiRadiant_mapRenameBegin();
void MultiRadiant_mapRenameEnd();

// ---- hooks called by the undo system (radiant/undo.cpp) ----
/// An undoable object is about to change (called for every change, in or out of a session).
void MultiRadiant_undoableSaved( Undoable* undoable );
void MultiRadiant_operationStarted();
void MultiRadiant_operationFinished( const char* command );
/// Session-aware undo/redo. Only called while MultiRadiant_active().
void MultiRadiant_undo();
void MultiRadiant_redo();
