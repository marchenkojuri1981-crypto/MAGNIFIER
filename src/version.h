#ifndef EM_VERSION_H
#define EM_VERSION_H

// Version number: shown in the tray tooltip, written to the log and to the exe properties.
// This file is also read by the resource compiler, so keep it plain ASCII.
#define EM_VERSION_MAJOR 0
#define EM_VERSION_MINOR 4
#define EM_VERSION_TEXT "0.4"

#define EM_WIDEN_(text) L##text
#define EM_WIDEN(text) EM_WIDEN_(text)
#define EM_VERSION EM_WIDEN(EM_VERSION_TEXT)

#endif // EM_VERSION_H
