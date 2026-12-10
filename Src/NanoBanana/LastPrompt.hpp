// *****************************************************************************
// The last prompt typed in the AI render panel, kept in a small UTF-8 file in
// the user's Archicad preferences folder so it survives closing the project
// and Archicad. (The add-on's ACAPI preferences are stored in the project, so
// they are not used for this.)
// *****************************************************************************

#pragma once

#ifndef NANOBANANA_LASTPROMPT_HPP
#define NANOBANANA_LASTPROMPT_HPP

#include "UniString.hpp"

namespace NanoBanana {

// Returns the stored prompt, or an empty string when none is stored.
// Call on the main thread (it resolves the preferences folder via ACAPI).
GS::UniString LoadLastPrompt ();

// Stores the prompt (an empty prompt clears the file's content). Returns true
// on success. Call on the main thread.
bool SaveLastPrompt (const GS::UniString& prompt);

} // namespace NanoBanana

#endif // NANOBANANA_LASTPROMPT_HPP
