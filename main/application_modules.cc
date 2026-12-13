#include "terminal_internal.h"

namespace note4::terminal {

bool TerminalApp::AddApplication(const char* id, const char* label, Creator creator,
                                 app::ApplicationPresentation presentation) {
    if (applications_.size() == factories_.size()) return false;
    auto& factory = factories_[applications_.size()];
    factory.owner = this;
    factory.creator = creator;
    return applications_.Add(id, label, factory, presentation);
}

bool TerminalApp::ComposeApplications() {
    using Icon = app::ApplicationIcon;
    using Text = i18n::Text;
    if (!AddApplication("launcher", "Launcher", CreateLauncher)) return false;
    // Top 6 high-utility fridge/tile apps live directly on Page 1 of the 2x3 App Deck.
    if (!AddApplication("clock", "CLOCK", CreateClock, {Icon::Clock, true, Text::ClockBoard})) return false;
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
    if (connectivity_ &&
        !AddApplication("connectivity", "CONNECTIVITY", CreateConnectivity, {Icon::Sync, true, Text::SyncAndLogs})) return false;
#endif
#if CONFIG_NOTE4_ENABLE_READER
    if (storage_ && !AddApplication("reader", "BOOK READER", CreateReader, {Icon::Book, true, Text::BookReader})) return false;
#endif
#if CONFIG_NOTE4_ENABLE_UTILITIES
    if (!AddApplication("utilities", "POCKET TOOLS", CreateUtilities, {Icon::App, true, Text::KitchenTools})) return false;
#endif
#if CONFIG_NOTE4_ENABLE_RUNTIME
    if (storage_ && !AddApplication("apps", "APPS", CreateMicroApps, {Icon::App, true, Text::Apps})) return false;
#endif
    if (!AddApplication("settings", "SETTINGS", CreateSettings, {Icon::Settings, true, Text::Settings})) return false;
    // Secondary / setup / diagnostic tools live cleanly inside the Tools submenu.
    if (!AddApplication("sleep-cover", "SLEEP COVER", CreateSleepCover, {Icon::Sleep, false, Text::SleepCover})) return false;
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
    if (connectivity_ && storage_ &&
        !AddApplication("book-transfer", "SEND BOOKS", CreateBookTransfer, {Icon::Transfer, false, Text::SendBooks})) return false;
#endif
#if CONFIG_NOTE4_ENABLE_USB_HOST
    if (usb_host_ && storage_ &&
        !AddApplication("usb-manager", "USB MANAGER", CreateUsbManager, {Icon::Transfer, false, Text::UsbManager})) return false;
#endif
    return AddApplication("showcase", "AUTO SHOWCASE", CreateShowcase, {Icon::App, false, Text::AutoShowcase}) &&
           AddApplication("gallery", "DISPLAY GALLERY", CreateGallery, {Icon::App, false, Text::DisplayGallery}) &&
           AddApplication("diagnostics", "HARDWARE TESTS", CreateDiagnostics, {Icon::App, false, Text::HardwareTests}) &&
           AddApplication("device-info", "DEVICE INFO", CreateDeviceInfo, {Icon::App, false, Text::DeviceInfo}) &&
           AddApplication("about", "ABOUT & LICENSE", CreateAbout, {Icon::App, false, Text::AboutLicense});
}

}  // namespace note4::terminal
