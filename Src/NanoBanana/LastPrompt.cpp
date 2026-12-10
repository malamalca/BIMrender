// *****************************************************************************
// Persisting the last prompt of the AI render panel (see LastPrompt.hpp).
// *****************************************************************************

#include "APIEnvir.h"
#include "ACAPinc.h"

#include "NanoBanana/LastPrompt.hpp"

#include "Location.hpp"
#include "FileSystem.hpp"
#include "File.hpp"

#include <string>

namespace NanoBanana {

// A prompt is short text; cap what we read back so a damaged file cannot
// flood the page.
static const UInt64 kMaxPromptBytes = 64 * 1024;

// <Archicad user preferences folder>/BIMrender/lastPrompt.txt
static bool LastPromptLocation (IO::Location& loc, bool createFolder)
{
    API_SpecFolderID specID = API_ApplicationPrefsFolderID;
    if (ACAPI_ProjectSettings_GetSpecFolder (&specID, &loc) != NoError)
        return false;
    loc.AppendToLocal (IO::Name ("BIMrender"));
    if (createFolder)
        IO::fileSystem.CreateFolderTree (loc);   // no-op if it already exists
    loc.AppendToLocal (IO::Name ("lastPrompt.txt"));
    return true;
}

GS::UniString LoadLastPrompt ()
{
    IO::Location loc;
    if (!LastPromptLocation (loc, false))
        return GS::EmptyUniString;

    // Uses IO::File (not std::ifstream) so Unicode paths open correctly on Windows.
    IO::File file (loc, IO::File::Fail);
    if (file.GetStatus () != NoError || file.Open (IO::File::ReadMode) != NoError)
        return GS::EmptyUniString;

    UInt64 length = 0;
    if (file.GetDataLength (&length) != NoError || length == 0 || length > kMaxPromptBytes) {
        file.Close ();
        return GS::EmptyUniString;
    }

    std::string bytes (static_cast<size_t> (length), '\0');
    USize read = 0;
    const GSErrCode err = file.ReadBin (&bytes[0], static_cast<USize> (length), &read);
    file.Close ();
    if (err != NoError || read != static_cast<USize> (length))
        return GS::EmptyUniString;

    return GS::UniString (bytes.c_str (), CC_UTF8);
}

bool SaveLastPrompt (const GS::UniString& prompt)
{
    IO::Location loc;
    if (!LastPromptLocation (loc, true))
        return false;

    const std::string bytes (prompt.ToCStr (0, MaxUSize, CC_UTF8).Get ());

    IO::File file (loc, IO::File::Create);
    if (file.GetStatus () != NoError || file.Open (IO::File::WriteEmptyMode) != NoError)
        return false;

    USize written = 0;
    GSErrCode err = NoError;
    if (!bytes.empty ())
        err = file.WriteBin (bytes.data (), static_cast<USize> (bytes.size ()), &written);
    file.Close ();
    return err == NoError && written == static_cast<USize> (bytes.size ());
}

} // namespace NanoBanana
