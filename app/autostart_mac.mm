// The Mac's login item: SMAppService.mainApp (ServiceManagement, macOS 13 and newer). The program is listed in System Settings > General >
// Login Items, where the person can turn it off; the system keeps that record, so nothing is kept here.
#include "autostart.h"

#import <AppKit/AppKit.h>
#import <ServiceManagement/ServiceManagement.h>

#include <QTimer>

#include <memory>

namespace jd {

namespace {

QString textOf(NSError *e) { return e ? QString::fromNSString(e.localizedDescription) : QString(); }

class SystemLoginItems : public LoginItemService {
public:
    bool available() const override
    {
        // (the service starts the application bundle it is in: a bare program has none)
        if (@available(macOS 13.0, *)) return [NSBundle.mainBundle.bundlePath hasSuffix:@".app"];
        return false;
    }
    LoginItemStatus status() const override
    {
        if (@available(macOS 13.0, *)) {
            switch (SMAppService.mainAppService.status) {
            case SMAppServiceStatusEnabled: return LoginItemStatus::Enabled;
            case SMAppServiceStatusRequiresApproval: return LoginItemStatus::RequiresApproval;
            case SMAppServiceStatusNotRegistered: return LoginItemStatus::NotRegistered;
            case SMAppServiceStatusNotFound: return LoginItemStatus::NotFound;
            }
        }
        return LoginItemStatus::NotFound;
    }
    bool registerItem(QString *why) override
    {
        if (@available(macOS 13.0, *)) {
            NSError *e = nil;
            if ([SMAppService.mainAppService registerAndReturnError:&e]) return true;
            if (why) *why = textOf(e);
        }
        return false;
    }
    bool unregisterItem(QString *why) override
    {
        if (@available(macOS 13.0, *)) {
            NSError *e = nil;
            if ([SMAppService.mainAppService unregisterAndReturnError:&e]) return true;
            if (why) *why = textOf(e);
        }
        return false;
    }
};

} // namespace

std::unique_ptr<LoginItemService> makeSystemLoginItemService() { return std::make_unique<SystemLoginItems>(); }

// A login item is started by the system with the "open application" event, and that event carries the mark keyAELaunchedAsLogInItem
// (AppKit's documented way for the older login items; that SMAppService starts the program the same way is not documented, so it is
// taken as a hint: with no mark, the window shows as it always did).
void whenLaunchedAtLogin(const std::function<void(bool)> &then)
{
    struct Once {
        std::function<void(bool)> then;
        bool done = false;
        id token = nil;
        void fire(bool atLogin)
        {
            if (done) return;
            done = true;
            if (token) [NSNotificationCenter.defaultCenter removeObserver:token];
            then(atLogin);
        }
    };
    auto once = std::make_shared<Once>();
    once->then = then;
    if (NSRunningApplication.currentApplication.finishedLaunching) {   // (too late to ask the event: it is gone)
        once->fire(false);
        return;
    }
    once->token = [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidFinishLaunchingNotification object:nil queue:nil
                                                              usingBlock:^(NSNotification *) {
        NSAppleEventDescriptor *event = NSAppleEventManager.sharedAppleEventManager.currentAppleEvent;
        const bool atLogin = event && event.eventID == kAEOpenApplication
            && [event paramDescriptorForKeyword:keyAEPropData].enumCodeValue == keyAELaunchedAsLogInItem;
        once->fire(atLogin);
    }];
    QTimer::singleShot(2000, [once] { once->fire(false); });
}

} // namespace jd
