#pragma once

// Scans for viruses with Windows' own Defender, when the user asks for it.
namespace scan {

int run(const wchar_t *what);  // a file, a folder or a drive

}
