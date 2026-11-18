#pragma once

// Loader lifecycle inside the game process.
//
//  start()      from DllMain: only creates the startup thread.
//  Startup      startup thread: log, settings, hooks, plugin loading.
//  GameReady    the game creates its first top-level window; game code is
//               unpacked by then. Plugins receive SML_EVENT_GAME_READY on
//               the game's thread before window creation returns.
//  Shutdown     the game calls ExitProcess; plugins receive
//               SML_EVENT_SHUTDOWN while everything is still alive.
//  detach()     from DllMain when the DLL is unloaded while the process
//               keeps running: flushes the log. Not called at process exit.
namespace sml::loader {

void start() noexcept;
void detach() noexcept;

} // namespace sml::loader
