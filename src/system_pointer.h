#pragma once

#include <windows.h>

#include "pointer_layers.h"

// Читает изображение указателя мыши средствами GDI. Запасной путь: основной источник формы —
// захват экрана (Desktop Duplication), он отдаёт указатель ровно таким, каким его рисует Windows.
// Этот путь нужен, пока захват форму ещё не прислал, и на случай, если не пришлёт вовсе.
bool ReadPointerWithGdi(HCURSOR cursor, PointerLayers& out);
