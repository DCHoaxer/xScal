#pragma once

#include <string>

// Frame Generation ships as Framegen.Pack2 beside the game executable. The
// pack holds the D3D12 presenter DLL and the DLSS, DLSS Frame Generation, FSR
// and XeSS runtimes it loads. Without the pack the game keeps its own D3D11
// swap chain.
namespace sf::modules::framegen {

// True when Framegen.Pack2 sits beside the game executable.
[[nodiscard]] bool PackExists() noexcept;

// Extracts Framegen.Pack2 into Data\XSCAL\Framegen and returns the path of
// the presenter DLL there, or an empty string when the pack is missing, cannot
// be read, or the DLL is not in place afterwards.
//
// While Data\XSCAL\Framegen\pack2.id holds the pack's id, a file that already
// exists is kept. When the id differs, every file whose SHA-256 differs from
// the packed copy is replaced, and the id is written once every file is in
// place.
[[nodiscard]] std::wstring ExtractPack() noexcept;

}
