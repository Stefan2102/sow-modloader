#pragma once

// Loader lifecycle inside the game process.
//
//  start()      from DllMain: only creates the startup thread.
//  Startup      startup thread: log, settings, window/exit hooks, overlay
//               frame hooks, plugin loading.
//  GameReady    the game created its main window (from its main thread, in
//               the function that then runs its message loop) and plugins
//               are loaded. Plugins receive SML_EVENT_GAME_READY on the
//               game's thread before window creation returns, or on the
//               startup thread if the window came first.
//  Shutdown     the game calls ExitProcess after destroying its window and
//               engine and running its static destructors; plugins receive
//               SML_EVENT_SHUTDOWN on a worker thread, time-boxed.
//
// Nothing runs at DLL_PROCESS_DETACH: the logger needs no flushing and no
// loader object with a locking destructor is ever destroyed.
namespace sml::loader {

void start() noexcept;

} // namespace sml::loader
