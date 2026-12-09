#pragma once

// Anonymus OS: aviso y actualización desde el servidor propio (sustituye al actualizador de Kefir).
//
// El servidor publica /os/latest.json  -> {"version": "1.6", "notes": "...", ...}
//                    y /os/latest.zip   -> el paquete completo de Anonymus OS.
// La versión instalada está en /switch/anonymus-updater/version (primera línea).
// La dirección del servidor se puede cambiar en /config/anonymus/server.txt (una línea, p. ej. http://1.2.3.4:8080).

#include <stop_token>
#include <string>

namespace sphaira::anonymus {

// true si esta SD tiene Anonymus OS (existe /switch/anonymus-updater/version)
bool IsInstalled();

// versión instalada ("" si no se sabe)
std::string InstalledVersion();

// mira el servidor en segundo plano; si hay versión nueva, muestra el aviso para actualizar
void CheckAndPrompt(std::stop_token token);

// aviso directo (desde el Updater): comprueba el servidor y ofrece actualizar o dice que ya está al día
void PromptFromUpdater(std::stop_token token);

} // namespace sphaira::anonymus
