// *****************************************************************************
// NanoBanana AI render panel - shared controls and logic hosting a DG::Browser
// and bridging it to the Archicad API (3D capture + Nano Banana image
// rendering).  Used by both NanoBananaDialog (modal) and NanoBananaPalette
// (modeless).
// *****************************************************************************

#include "APIEnvir.h"
#include "ACAPinc.h"
#include "DG.h"
#include <ResourceIds.hpp>

#include "Common/NanoBananaPanel.hpp"
#include "Dialogs/dlgNanoBananaSettings.hpp"
#include "NanoBanana/Capture3D.hpp"
#include "NanoBanana/GeminiClient.hpp"
#include "NanoBanana/LastPrompt.hpp"
#include "NanoBanana/PlacePicture.hpp"
#include "NanoBanana/SaveImageFile.hpp"
#include "NanoBanana/FluxClient.hpp"
#include "NanoBanana/WebUIClient.hpp"
#include "NanoBanana/Settings.hpp"

#include "JSValues.hpp"

#include <MessageLoopExecutor.hpp>
#include <FunctionRunnable.hpp>
#include <functional>
#include <thread>

// ---------------------------------------------------------------------------
// Load the embedded HTML page from the 'DATA' resource.
// ---------------------------------------------------------------------------
static GS::UniString LoadHtmlFromResource ()
{
    GS::UniString resourceData;
    GSHandle data = RSLoadResource ('DATA', ACAPI_GetOwnResModule (), ID_DATA_NANOBANANA_HTML);
    if (data != nullptr) {
        const GSSize handleSize = BMhGetSize (data);
        resourceData.Append (*data, handleSize, CC_UTF8);   // the page is UTF-8 (emoji, …, ‹›)
        BMhKill (&data);
    }
    return resourceData;
}

// ---------------------------------------------------------------------------
// JS bridge helpers
// ---------------------------------------------------------------------------
static GS::UniString GetStringParam (GS::Ref<JS::Base> jsVariable)
{
    GS::Ref<JS::Value> jsValue = GS::DynamicCast<JS::Value> (jsVariable);
    if (jsValue != nullptr && jsValue->GetType () == JS::Value::STRING)
        return jsValue->GetString ();
    return GS::EmptyUniString;
}

// The Render call receives a fixed-position array:
//   [0] prompt
//   [1] working image data URL
//   [2] original capture data URL  ("" when same as the working image)
//   [3] prompt history             ("" when none)
//   [4] region mask data URL       ("" when no region; used by the Local backend)
//   [5..] user reference image data URLs
static void GetRenderParams (GS::Ref<JS::Base> params,
                             GS::UniString& prompt,
                             GS::UniString& dataUrl,
                             GS::UniString& originalCapture,
                             GS::UniString& mask,
                             GS::Array<GS::UniString>& refs,
                             GS::UniString& promptHistory)
{
    refs.Clear ();
    originalCapture.Clear ();
    promptHistory.Clear ();
    mask.Clear ();
    GS::Ref<JS::Array> arr = GS::DynamicCast<JS::Array> (params);
    if (arr == nullptr)
        return;
    const GS::Array<GS::Ref<JS::Base>>& items = arr->GetItemArray ();
    if (items.GetSize () >= 1) prompt          = GetStringParam (items[0]);
    if (items.GetSize () >= 2) dataUrl         = GetStringParam (items[1]);
    if (items.GetSize () >= 3) originalCapture = GetStringParam (items[2]);
    if (items.GetSize () >= 4) promptHistory   = GetStringParam (items[3]);
    if (items.GetSize () >= 5) mask            = GetStringParam (items[4]);

    for (UIndex i = 5; i < items.GetSize (); ++i)
        refs.Push (GetStringParam (items[i]));
}

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------
NanoBananaPanel::NanoBananaPanel (DG::Dialog& panel, short /*resId*/) :
    panel_   (panel),
    browser  (panel, BrowserId)
{
    panel_.Attach (*this);
}

NanoBananaPanel::~NanoBananaPanel ()
{
    panel_.Detach (*this);
}

// ---------------------------------------------------------------------------
// Browser init + JS object registration
// ---------------------------------------------------------------------------
void NanoBananaPanel::InitBrowserControl ()
{
    // Register the JS bridge BEFORE loading the page. On macOS (WKWebView) the
    // browser injects registered JS objects into the page at load time, so a
    // registration that happens after LoadHTML never reaches the document and
    // window.ARUTILS stays undefined (leaving the Capture button permanently
    // disabled). On Windows (WebView2) the order is not significant, but doing
    // it first is correct on both platforms.
    RegisterJavaScriptObject ();
    browser.LoadHTML (LoadHtmlFromResource ());
}

// ---------------------------------------------------------------------------
// ACAPI and DG calls are only valid on the main (message-loop) thread, but
// which thread the browser delivers JS callbacks on is a CEF implementation
// detail (observed: main thread on macOS, worker thread on Windows). Every
// handler below therefore marshals its Archicad-touching work through
// RunOnMainThread, which is a plain inline call when already on the main
// thread. The long-running network calls stay on the calling thread so the
// UI keeps responding while a render is in flight.
// ---------------------------------------------------------------------------
static std::thread::id mainThreadId;

static void RunOnMainThread (const std::function<void ()>& fn)
{
    if (std::this_thread::get_id () == mainThreadId) {
        fn ();
        return;
    }
    GS::MessageLoopExecutor ().ExecuteAndWait (GS::RunnableTask (new GS::FunctionRunnable (fn)));
}

void NanoBananaPanel::RegisterJavaScriptObject ()
{
    mainThreadId = std::this_thread::get_id ();   // registration runs on the main thread

    JS::Object* jsACAPI = new JS::Object ("ARUTILS");

    // Booleans are returned as the strings "true"/"false": on macOS the CEF
    // bridge delivers a JS::Value(bool) to the page as an empty string, so a
    // native `true` arrives falsy and e.g. the Capture button never enables.
    // Strings cross the bridge intact on both platforms; the page parses them
    // with asBool().
    auto boolValue = [] (bool b) -> GS::Ref<JS::Base> {
        return new JS::Value (GS::UniString (b ? "true" : "false"));
    };

    // Is the 3D window currently active?  -> "true" | "false"
    jsACAPI->AddItem (new JS::Function ("Is3DActive", [boolValue] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        bool active = false;
        RunOnMainThread ([&] { active = NanoBanana::Is3DWindowActive (); });
        return boolValue (active);
    }));

    // Start capturing the current 3D view -> "true" | "false" (started?).
    // The capture runs as a deferred task from the event loop, because
    // ACAPI_ProjectOperation_Save is refused inside this bridge callback
    // (APIERR_REFUSEDCMD). The page polls GetAsyncResult for the outcome.
    // Start* results: "true" when the deferred task was scheduled, otherwise
    // an "ERROR: <reason>" text the page shows in the status line.
    jsACAPI->AddItem (new JS::Function ("Capture3D", [] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        GS::UniString startErr;
        RunOnMainThread ([&] {
            startErr = NanoBanana::StartDeferredTask ([] () -> GS::UniString {
                GSErrCode saveErr = NoError;
                GS::UniString dataUrl = NanoBanana::CaptureCurrent3DAsDataUrl (&saveErr);
                if (!dataUrl.IsEmpty ())
                    return dataUrl;
                // APIERR_REFUSEDCMD from the picture export in command context
                // means Archicad itself refuses to save — the documented case
                // is the Demo version, which cannot save anything.
                if (saveErr == APIERR_REFUSEDCMD)
                    return GS::UniString ("ERROR: Archicad refused to export the view. "
                                          "The Demo version cannot save; a full license is required.");
                return GS::UniString ("ERROR: Could not capture. Make sure the 3D window is active.");
            });
        });
        return new JS::Value (startErr.IsEmpty () ? GS::UniString ("true") : startErr);
    }));

    // Poll the pending deferred task (capture / save / settings)
    // -> "PENDING" | task result | "" (no task active)
    jsACAPI->AddItem (new JS::Function ("GetAsyncResult", [] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        GS::UniString result;
        RunOnMainThread ([&] { result = NanoBanana::FetchDeferredResult (); });
        return new JS::Value (result);
    }));

    // Is the active provider configured enough to run?  -> "true" | "false"
    jsACAPI->AddItem (new JS::Function ("HasApiKey", [boolValue] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        bool configured = false;
        RunOnMainThread ([&] { configured = NanoBanana::IsConfigured (); });
        return boolValue (configured);
    }));

    // Which backend is active?  -> "gemini" | "gemini-mask" | "flux" | "local"
    // The page uses this to send the right region payload (marker vs. mask).
    // "gemini-mask" is Gemini with a model that takes a hard edit mask
    // (GeminiModelSupportsMask); plain "gemini" gets the marker overlay.
    jsACAPI->AddItem (new JS::Function ("GetProvider", [] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        NanoBanana::Provider provider = NanoBanana::Provider::Gemini;
        GS::UniString geminiModel;
        RunOnMainThread ([&] {
            provider    = NanoBanana::LoadProvider ();
            geminiModel = NanoBanana::LoadModel ();
        });
        switch (provider) {
            case NanoBanana::Provider::Flux:  return new JS::Value (GS::UniString ("flux"));
            case NanoBanana::Provider::Local: return new JS::Value (GS::UniString ("local"));
            default:
                return new JS::Value (GS::UniString (NanoBanana::GeminiModelSupportsMask (geminiModel)
                                                     ? "gemini-mask" : "gemini"));
        }
    }));

    // Open the settings dialog -> "true" | "ERROR: <reason>" (started?).
    // Runs as a message-loop UI task: opened inline here it crashes (nested
    // event loop in a blocked CEF IPC call), and opened inside the module
    // command it never becomes visible on macOS. The page polls
    // GetAsyncResult; the task result is "true" when the active provider is
    // configured.
    jsACAPI->AddItem (new JS::Function ("OpenSettings", [] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        GS::UniString startErr;
        RunOnMainThread ([&] {
            startErr = NanoBanana::StartDeferredUiTask ([] () -> GS::UniString {
                NanoBanana::NbDebugLog ("settings task: invoking dialog");
                const bool ok = ShowNanoBananaSettingsDialog ();
                NanoBanana::NbDebugLog ("settings task: dialog returned %ld", (long) (ok ? 1 : 0));
                return GS::UniString (NanoBanana::IsConfigured () ? "true" : "false");
            });
        });
        return new JS::Value (startErr.IsEmpty () ? GS::UniString ("true") : startErr);
    }));

    // Render: params = [prompt, mainImage, originalCapture?, userRef1?, ...] -> new data URL, or "ERROR: <msg>"
    jsACAPI->AddItem (new JS::Function ("Render", [] (GS::Ref<JS::Base> params) -> GS::Ref<JS::Base> {
        GS::UniString prompt, dataUrl, originalCapture, promptHistory, mask;
        GS::Array<GS::UniString> refs;
        GetRenderParams (params, prompt, dataUrl, originalCapture, mask, refs, promptHistory);

        // Snapshot all settings on the main thread; the network call below
        // then runs without touching the Archicad preferences.
        bool configured = false;
        NanoBanana::Provider provider = NanoBanana::Provider::Gemini;
        GS::UniString geminiKey, geminiModel, fluxKey, fluxUrl, fluxModel, localUrl;
        RunOnMainThread ([&] {
            configured  = NanoBanana::IsConfigured ();
            provider    = NanoBanana::LoadProvider ();
            geminiKey   = NanoBanana::LoadApiKey ();
            geminiModel = NanoBanana::LoadModel ();
            fluxKey     = NanoBanana::LoadFluxKey ();
            fluxUrl     = NanoBanana::LoadFluxUrl ();
            fluxModel   = NanoBanana::LoadFluxModel ();
            localUrl    = NanoBanana::LoadLocalUrl ();
        });

        if (!configured)
            return new JS::Value (GS::UniString ("ERROR: Image backend not configured. Open settings first."));

        GS::UniString outDataUrl, errMsg;
        bool ok = false;
        switch (provider) {
            case NanoBanana::Provider::Flux:
                ok = NanoBanana::FluxRenderImage (fluxKey, fluxUrl, fluxModel, prompt, dataUrl, mask,
                                                  promptHistory, outDataUrl, errMsg);
                break;
            case NanoBanana::Provider::Local:
                ok = NanoBanana::WebUIRenderImage (localUrl, prompt, dataUrl, mask,
                                                   promptHistory, outDataUrl, errMsg);
                break;
            default:
                ok = NanoBanana::RenderImage (geminiKey, geminiModel, prompt, dataUrl, originalCapture,
                                              refs, promptHistory, mask, outDataUrl, errMsg);
                break;
        }

        if (ok)
            return new JS::Value (outDataUrl);
        return new JS::Value (GS::UniString ("ERROR: ") + errMsg);
    }));

    // Save a data URL image -> "true" | "ERROR: <reason>" (started?).
    // Like OpenSettings this runs as a message-loop UI task: a modal dialog
    // opened inline in this bridge callback nests an event loop inside a
    // blocked CEF IPC call and crashes Archicad. The page polls GetAsyncResult
    // with no timeout (the dialog may stay open indefinitely) for
    // "SAVED:<path>" | "CANCELLED" | "ERROR: <reason>".
    //
    // Where the native Save dialog cannot be driven from here yet - macOS, see
    // NanoBanana::IsFileDialogAvailable - the task writes into
    // <Documents>/BIMrender without asking and reveals the file instead, which
    // is what every platform did before.
    jsACAPI->AddItem (new JS::Function ("SaveImage", [] (GS::Ref<JS::Base> params) -> GS::Ref<JS::Base> {
        const GS::UniString dataUrl = GetStringParam (params);
        GS::UniString startErr;
        RunOnMainThread ([&] {
            startErr = NanoBanana::StartDeferredUiTask ([dataUrl] () -> GS::UniString {
                const GS::UniString saveRes = NanoBanana::IsFileDialogAvailable ()
                    ? NanoBanana::SaveImageWithDialog (dataUrl)
                    : NanoBanana::SaveImageToDefaultFolder (dataUrl);
                if (saveRes.BeginsWith (GS::UniString ("ERROR:")) ||
                    saveRes == GS::UniString (NanoBanana::SaveCancelled))
                {
                    return saveRes;                                 // pass through
                }
                return GS::UniString ("SAVED:") + saveRes;          // success -> saved path
            });
        });
        return new JS::Value (startErr.IsEmpty () ? GS::UniString ("true") : startErr);
    }));

    // Open an image file to work on instead of a 3D capture
    // -> "true" | "NODIALOG" | "ERROR: <reason>" (started?).
    // Same deferred UI task as SaveImage, for the same reason, and the page
    // polls GetAsyncResult for "LOADED:<data URL>" | "CANCELLED" |
    // "ERROR: <reason>".
    //
    // "NODIALOG" means this platform cannot drive the native Open dialog from
    // here (macOS, see NanoBanana::IsFileDialogAvailable) and no task was
    // started: the page then falls back to its own <input type="file">, the
    // mechanism its attachment picker already uses on both platforms. There is
    // no silent fallback to be had for opening a file the way there is for
    // saving one, so the page has to do the asking.
    jsACAPI->AddItem (new JS::Function ("LoadImage", [] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        if (!NanoBanana::IsFileDialogAvailable ())
            return new JS::Value (GS::UniString ("NODIALOG"));

        GS::UniString startErr;
        RunOnMainThread ([&] {
            startErr = NanoBanana::StartDeferredUiTask ([] () -> GS::UniString {
                const GS::UniString loadRes = NanoBanana::LoadImageWithDialog ();
                if (loadRes.BeginsWith (GS::UniString ("ERROR:")) ||
                    loadRes == GS::UniString (NanoBanana::SaveCancelled))
                {
                    return loadRes;                                 // pass through
                }
                return GS::UniString ("LOADED:") + loadRes;         // success -> data URL
            });
        });
        return new JS::Value (startErr.IsEmpty () ? GS::UniString ("true") : startErr);
    }));

    // Can the active window hold a figure?  -> "true" | "false"
    // Drives the Place button the same way Is3DActive drives Capture: the
    // palette is modeless, so the active window can change at any time.
    jsACAPI->AddItem (new JS::Function ("CanPlaceImage", [boolValue] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        bool can = false;
        RunOnMainThread ([&] { can = NanoBanana::CanPlacePictureInCurrentWindow (); });
        return boolValue (can);
    }));

    // Place a data URL image into the active 2D window as a figure
    // -> "true" | "ERROR: <reason>" (started?). Creating an element needs
    // command context, so this runs as a deferred module-command task like the
    // capture; the page polls GetAsyncResult for "PLACED:<window title>".
    jsACAPI->AddItem (new JS::Function ("PlaceImage", [] (GS::Ref<JS::Base> params) -> GS::Ref<JS::Base> {
        const GS::UniString dataUrl = GetStringParam (params);
        GS::UniString startErr;
        RunOnMainThread ([&] {
            startErr = NanoBanana::StartDeferredTask ([dataUrl] () -> GS::UniString {
                const GS::UniString res = NanoBanana::PlaceDataUrlAsPicture (dataUrl);
                if (res.BeginsWith (GS::UniString ("ERROR:")))
                    return res;                                    // pass the reason through
                return GS::UniString ("PLACED:") + res;            // success -> window title
            });
        });
        return new JS::Value (startErr.IsEmpty () ? GS::UniString ("true") : startErr);
    }));

    // Expand a brief prompt into a detailed one via a Gemini text model.
    // Uses the Gemini key regardless of the active provider -> new prompt, or "ERROR: <msg>"
    jsACAPI->AddItem (new JS::Function ("EnhancePrompt", [] (GS::Ref<JS::Base> params) -> GS::Ref<JS::Base> {
        GS::UniString apiKey;
        RunOnMainThread ([&] { apiKey = NanoBanana::LoadApiKey (); });

        GS::UniString outText, errMsg;
        if (NanoBanana::EnhancePromptText (apiKey, GetStringParam (params), outText, errMsg))
            return new JS::Value (outText);
        return new JS::Value (GS::UniString ("ERROR: ") + errMsg);
    }));

    // Last prompt of the panel, persisted across projects and Archicad sessions.
    // LoadLastPrompt -> stored text ("" when none); SaveLastPrompt(text) -> "true" | "false"
    jsACAPI->AddItem (new JS::Function ("LoadLastPrompt", [] (GS::Ref<JS::Base>) -> GS::Ref<JS::Base> {
        GS::UniString text;
        RunOnMainThread ([&] { text = NanoBanana::LoadLastPrompt (); });
        return new JS::Value (text);
    }));
    jsACAPI->AddItem (new JS::Function ("SaveLastPrompt", [] (GS::Ref<JS::Base> params) -> GS::Ref<JS::Base> {
        const GS::UniString text = GetStringParam (params);
        bool ok = false;
        RunOnMainThread ([&] { ok = NanoBanana::SaveLastPrompt (text); });
        return new JS::Value (GS::UniString (ok ? "true" : "false"));
    }));

    browser.RegisterAsynchJSObject (jsACAPI);
}

// ---------------------------------------------------------------------------
// Panel events
// ---------------------------------------------------------------------------
void NanoBananaPanel::PanelOpened (const DG::PanelOpenEvent&)
{
    InitBrowserControl ();
}

void NanoBananaPanel::PanelResized (const DG::PanelResizeEvent& ev)
{
    const short dh = ev.GetHorizontalChange ();
    const short dv = ev.GetVerticalChange ();

    panel_.BeginMoveResizeItems ();
    browser.Resize (dh, dv);          // browser grows with the panel
    panel_.EndMoveResizeItems ();
}
