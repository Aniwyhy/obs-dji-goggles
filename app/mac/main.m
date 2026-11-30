/*
 * Goggles Stream for macOS: mirrors a display to DJI Goggles 2 / Integra
 * over USB. ScreenCaptureKit captures and scales the display to 1920x1080
 * NV12 in hardware; app/common/stream.c encodes and sends it.
 */
#import <AppKit/AppKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <os/lock.h>

#include "stream.h"

static NSString *const kPrefBitrate = @"bitrateMbps";
static NSString *const kPrefFps = @"fps";
static NSString *const kPrefDisplay = @"displayID";

static const int kWidth = 1920, kHeight = 1080;

static void engine_log(goggles_log_level level, const char *msg, void *userdata)
{
	(void)userdata;
	if (level <= GOGGLES_LOG_INFO)
		NSLog(@"[goggles] %s", msg);
}

/* ---- capture -------------------------------------------------------------- */

@interface Capture : NSObject <SCStreamOutput, SCStreamDelegate>
@property(nonatomic, copy) void (^onStop)(NSError *error);
- (void)attach:(stream_t *)engine;
- (void)detach;
@end

@implementation Capture {
	os_unfair_lock _lock;
	stream_t *_engine;
}

- (instancetype)init
{
	if ((self = [super init]))
		_lock = OS_UNFAIR_LOCK_INIT;
	return self;
}

- (void)attach:(stream_t *)engine
{
	os_unfair_lock_lock(&_lock);
	_engine = engine;
	os_unfair_lock_unlock(&_lock);
}

- (void)detach
{
	os_unfair_lock_lock(&_lock);
	_engine = NULL;
	os_unfair_lock_unlock(&_lock);
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type
{
	if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sb))
		return;

	CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
	if (atts && CFArrayGetCount(atts) > 0) {
		NSDictionary *a = (__bridge NSDictionary *)CFArrayGetValueAtIndex(atts, 0);
		NSNumber *status = a[SCStreamFrameInfoStatus];
		if (status && status.integerValue != SCFrameStatusComplete)
			return; /* idle / blank frames carry no new pixels */
	}

	CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
	if (!pb || CVPixelBufferGetPlaneCount(pb) < 2)
		return;
	if ((int)CVPixelBufferGetWidth(pb) != kWidth || (int)CVPixelBufferGetHeight(pb) != kHeight)
		return;

	CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	os_unfair_lock_lock(&_lock);
	if (_engine)
		stream_put_nv12(_engine, CVPixelBufferGetBaseAddressOfPlane(pb, 0),
				CVPixelBufferGetBytesPerRowOfPlane(pb, 0), CVPixelBufferGetBaseAddressOfPlane(pb, 1),
				CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
	os_unfair_lock_unlock(&_lock);
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error
{
	void (^cb)(NSError *) = self.onStop;
	if (cb)
		dispatch_async(dispatch_get_main_queue(), ^{
			cb(error);
		});
}
@end

/* ---- app ------------------------------------------------------------------ */

@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation AppDelegate {
	NSWindow *_window;
	NSPopUpButton *_displayPopup, *_bitratePopup, *_fpsPopup;
	NSButton *_startButton;
	NSView *_dot;
	NSTextField *_statusLabel, *_detailLabel, *_statsLabel;
	NSTimer *_timer;

	stream_t *_engine;
	SCStream *_scStream;
	Capture *_capture;
	dispatch_queue_t _captureQueue;
	id<NSObject> _activity;
	BOOL _starting;
	BOOL _demo; /* --demo-streaming: show a fake "streaming" status (screenshots) */
}

static NSTextField *label(NSString *text, CGFloat size, NSFontWeight weight, NSColor *color)
{
	NSTextField *l = [NSTextField labelWithString:text];
	l.font = [NSFont systemFontOfSize:size weight:weight];
	l.textColor = color;
	l.lineBreakMode = NSLineBreakByTruncatingTail;
	return l;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	NSArray<NSString *> *args = NSProcessInfo.processInfo.arguments;
	NSUInteger snap = [args indexOfObject:@"--snapshot"];
	_demo = [args containsObject:@"--demo-streaming"];
	[self buildMenu];
	[self buildWindow];
	[self reloadDisplays];
	if (snap != NSNotFound && snap + 1 < args.count) {
		/* Render the window to a PNG without showing it, then quit. */
		[self updateStatus];
		NSView *v = _window.contentView;
		[v layoutSubtreeIfNeeded];
		NSBitmapImageRep *rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
		[v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
		NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
		BOOL ok = [png writeToFile:args[snap + 1] atomically:YES];
		exit(ok ? 0 : 1);
	}
	[_window makeKeyAndOrderFront:nil];
	[[NSNotificationCenter defaultCenter] addObserver:self
						 selector:@selector(reloadDisplays)
						     name:NSApplicationDidChangeScreenParametersNotification
						   object:nil];
	[self updateStatus];
	[NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app
{
	return YES;
}

- (void)applicationWillTerminate:(NSNotification *)note
{
	[self stopStreaming];
}

- (void)buildMenu
{
	NSString *name = @"Goggles Stream";
	NSMenu *bar = [NSMenu new];
	NSMenuItem *appItem = [NSMenuItem new];
	[bar addItem:appItem];
	NSMenu *appMenu = [NSMenu new];
	[appMenu addItemWithTitle:[@"About " stringByAppendingString:name]
			   action:@selector(orderFrontStandardAboutPanel:)
		    keyEquivalent:@""];
	[appMenu addItem:[NSMenuItem separatorItem]];
	[appMenu addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
	[appMenu addItem:[NSMenuItem separatorItem]];
	[appMenu addItemWithTitle:[@"Quit " stringByAppendingString:name]
			   action:@selector(terminate:)
		    keyEquivalent:@"q"];
	appItem.submenu = appMenu;

	NSMenuItem *winItem = [NSMenuItem new];
	[bar addItem:winItem];
	NSMenu *winMenu = [[NSMenu alloc] initWithTitle:@"Window"];
	[winMenu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
	[winMenu addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
	winItem.submenu = winMenu;
	NSApp.mainMenu = bar;
	NSApp.windowsMenu = winMenu;
}

- (void)buildWindow
{
	_window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 460, 360)
					      styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
							NSWindowStyleMaskMiniaturizable
						backing:NSBackingStoreBuffered
						  defer:NO];
	_window.title = @"Goggles Stream";
	_window.delegate = self;
	_window.releasedWhenClosed = NO;

	NSTextField *title = label(@"Goggles Stream", 20, NSFontWeightSemibold, NSColor.labelColor);
	NSTextField *subtitle = label(@"Mirror your screen to DJI Goggles 2 or Goggles Integra over USB.", 12,
				      NSFontWeightRegular, NSColor.secondaryLabelColor);

	_displayPopup = [NSPopUpButton new];
	_bitratePopup = [NSPopUpButton new];
	for (NSNumber *m in @[ @8, @12, @16, @20 ]) {
		[_bitratePopup addItemWithTitle:[NSString stringWithFormat:@"%@ Mbit/s%@", m,
									  m.intValue == 16 ? @" (default)" : @""]];
		_bitratePopup.lastItem.tag = m.intValue;
	}
	_fpsPopup = [NSPopUpButton new];
	for (NSNumber *f in @[ @60, @90, @100 ]) {
		[_fpsPopup addItemWithTitle:[NSString stringWithFormat:@"%@ fps%@", f,
								      f.intValue == 60 ? @" (default)" : @""]];
		_fpsPopup.lastItem.tag = f.intValue;
	}
	NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
	[_bitratePopup selectItemWithTag:[d integerForKey:kPrefBitrate] ?: 16];
	[_fpsPopup selectItemWithTag:[d integerForKey:kPrefFps] ?: 60];

	NSGridView *grid = [NSGridView gridViewWithViews:@[
		@[ label(@"Display", 13, NSFontWeightRegular, NSColor.labelColor), _displayPopup ],
		@[ label(@"Bitrate", 13, NSFontWeightRegular, NSColor.labelColor), _bitratePopup ],
		@[ label(@"Frame rate", 13, NSFontWeightRegular, NSColor.labelColor), _fpsPopup ],
	]];
	grid.rowSpacing = 10;
	grid.columnSpacing = 12;
	[grid columnAtIndex:0].xPlacement = NSGridCellPlacementTrailing;
	[grid columnAtIndex:1].width = 300;
	for (NSInteger r = 0; r < grid.numberOfRows; r++)
		[grid rowAtIndex:r].yPlacement = NSGridCellPlacementCenter;

	_dot = [NSView new];
	_dot.wantsLayer = YES;
	_dot.layer.cornerRadius = 5;
	[_dot.widthAnchor constraintEqualToConstant:10].active = YES;
	[_dot.heightAnchor constraintEqualToConstant:10].active = YES;
	_statusLabel = label(@"", 14, NSFontWeightMedium, NSColor.labelColor);
	NSStackView *statusRow = [NSStackView stackViewWithViews:@[ _dot, _statusLabel ]];
	statusRow.spacing = 8;
	_detailLabel = label(@"", 12, NSFontWeightRegular, NSColor.secondaryLabelColor);
	_statsLabel = label(@"", 11, NSFontWeightRegular, NSColor.tertiaryLabelColor);
	_statsLabel.font = [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular];

	NSBox *statusBox = [NSBox new];
	statusBox.boxType = NSBoxCustom;
	statusBox.cornerRadius = 8;
	statusBox.borderWidth = 0;
	statusBox.fillColor = [NSColor.labelColor colorWithAlphaComponent:0.05];
	statusBox.contentViewMargins = NSMakeSize(12, 10);
	NSStackView *statusStack = [NSStackView stackViewWithViews:@[ statusRow, _detailLabel, _statsLabel ]];
	statusStack.orientation = NSUserInterfaceLayoutOrientationVertical;
	statusStack.alignment = NSLayoutAttributeLeading;
	statusStack.spacing = 4;
	statusBox.contentView = statusStack;

	_startButton = [NSButton buttonWithTitle:@"Start Streaming" target:self action:@selector(toggle:)];
	_startButton.keyEquivalent = @"\r";
	_startButton.controlSize = NSControlSizeLarge;

	NSTextField *help = [NSTextField wrappingLabelWithString:
						 @"Use a USB-A to USB-C data cable (USB-C to USB-C won't work). On the "
						 @"goggles, open More → DJI Virtual Flight."];
	help.font = [NSFont systemFontOfSize:11];
	help.textColor = NSColor.secondaryLabelColor;

	NSStackView *root = [NSStackView stackViewWithViews:@[ title, subtitle, grid, statusBox, _startButton, help ]];
	root.orientation = NSUserInterfaceLayoutOrientationVertical;
	root.alignment = NSLayoutAttributeLeading;
	root.spacing = 14;
	[root setCustomSpacing:4 afterView:title];
	root.edgeInsets = NSEdgeInsetsMake(20, 24, 20, 24);
	root.translatesAutoresizingMaskIntoConstraints = NO;

	NSView *content = _window.contentView;
	[content addSubview:root];
	[NSLayoutConstraint activateConstraints:@[
		[root.leadingAnchor constraintEqualToAnchor:content.leadingAnchor],
		[root.trailingAnchor constraintEqualToAnchor:content.trailingAnchor],
		[root.topAnchor constraintEqualToAnchor:content.topAnchor],
		[root.bottomAnchor constraintEqualToAnchor:content.bottomAnchor],
		[statusBox.widthAnchor constraintEqualToAnchor:root.widthAnchor constant:-48],
		[help.widthAnchor constraintEqualToAnchor:root.widthAnchor constant:-48],
		[_startButton.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-24],
	]];
	[_window center];
}

- (void)reloadDisplays
{
	NSNumber *saved = [NSUserDefaults.standardUserDefaults objectForKey:kPrefDisplay];
	NSInteger current = _displayPopup.selectedItem ? _displayPopup.selectedItem.tag : saved.integerValue;
	[_displayPopup removeAllItems];
	for (NSScreen *screen in NSScreen.screens) {
		NSNumber *num = screen.deviceDescription[@"NSScreenNumber"];
		CGDirectDisplayID did = num.unsignedIntValue;
		size_t pw = CGDisplayPixelsWide(did), ph = CGDisplayPixelsHigh(did);
		CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
		if (mode) { /* native pixels, not points, on Retina displays */
			pw = CGDisplayModeGetPixelWidth(mode);
			ph = CGDisplayModeGetPixelHeight(mode);
			CGDisplayModeRelease(mode);
		}
		NSString *name = screen.localizedName;
		NSString *title = [NSString stringWithFormat:@"%@ (%zu×%zu)%@", name, pw, ph,
							     CGDisplayIsMain(did) ? @" – main" : @""];
		[_displayPopup addItemWithTitle:title];
		_displayPopup.lastItem.tag = did;
	}
	if (current && [_displayPopup indexOfItemWithTag:current] >= 0)
		[_displayPopup selectItemWithTag:current];
}

- (void)toggle:(id)sender
{
	if (_engine || _starting)
		[self stopStreaming];
	else
		[self startStreaming];
	[self updateStatus];
}

- (void)alert:(NSString *)title info:(NSString *)info
{
	NSAlert *a = [NSAlert new];
	a.messageText = title;
	a.informativeText = info;
	[a beginSheetModalForWindow:_window completionHandler:nil];
}

- (void)startStreaming
{
	if (!CGPreflightScreenCaptureAccess()) {
		CGRequestScreenCaptureAccess();
		[self alert:@"Screen recording permission needed"
		       info:@"Allow Goggles Stream in System Settings → Privacy & Security → Screen & System Audio "
			    @"Recording, then quit and reopen Goggles Stream."];
		return;
	}

	int mbps = (int)_bitratePopup.selectedItem.tag, fps = (int)_fpsPopup.selectedItem.tag;
	CGDirectDisplayID displayID = (CGDirectDisplayID)_displayPopup.selectedItem.tag;
	NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
	[d setInteger:mbps forKey:kPrefBitrate];
	[d setInteger:fps forKey:kPrefFps];
	[d setInteger:displayID forKey:kPrefDisplay];

	stream_config cfg = {
		.width = kWidth,
		.height = kHeight,
		.fps = fps,
		.bitrate_kbps = mbps * 1000,
		.log = engine_log,
	};
	_engine = stream_start(&cfg);
	if (!_engine) {
		[self alert:@"Could not start" info:@"The video encoder or USB access could not be initialised."];
		return;
	}
	_starting = YES;
	_activity = [NSProcessInfo.processInfo
		beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical |
					 NSActivityIdleDisplaySleepDisabled
				  reason:@"Streaming to goggles"];

	_capture = [Capture new];
	[_capture attach:_engine];
	__weak AppDelegate *weakSelf = self;
	_capture.onStop = ^(NSError *error) {
		AppDelegate *s = weakSelf;
		if (!s || !s->_engine)
			return;
		[s stopStreaming];
		[s updateStatus];
		[s alert:@"Screen capture stopped" info:error.localizedDescription ?: @""];
	};
	if (!_captureQueue)
		_captureQueue = dispatch_queue_create("goggles.capture", DISPATCH_QUEUE_SERIAL);

	[SCShareableContent
		getShareableContentExcludingDesktopWindows:NO
				       onScreenWindowsOnly:YES
					 completionHandler:^(SCShareableContent *content, NSError *error) {
						 dispatch_async(dispatch_get_main_queue(), ^{
							 [weakSelf beginCaptureWithContent:content
										 display:displayID
										     fps:fps
										   error:error];
						 });
					 }];
}

- (void)beginCaptureWithContent:(SCShareableContent *)content
			display:(CGDirectDisplayID)displayID
			    fps:(int)fps
			  error:(NSError *)error
{
	if (!_starting) /* stopped meanwhile */
		return;
	SCDisplay *display = nil;
	for (SCDisplay *dsp in content.displays)
		if (dsp.displayID == displayID)
			display = dsp;
	if (!display)
		display = content.displays.firstObject;
	if (!display) {
		[self stopStreaming];
		[self updateStatus];
		[self alert:@"No display to capture" info:error.localizedDescription ?: @"Screen capture is not available."];
		return;
	}

	/* Keep this app's own window out of the picture. */
	NSMutableArray<SCRunningApplication *> *exclude = [NSMutableArray new];
	for (SCRunningApplication *app in content.applications)
		if (app.processID == NSProcessInfo.processInfo.processIdentifier)
			[exclude addObject:app];
	SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display
					       excludingApplications:exclude
						    exceptingWindows:@[]];

	SCStreamConfiguration *cfg = [SCStreamConfiguration new];
	cfg.width = kWidth;
	cfg.height = kHeight;
	cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	cfg.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
	cfg.minimumFrameInterval = CMTimeMake(1, fps);
	cfg.queueDepth = 5;
	cfg.showsCursor = YES;
	cfg.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
	if (@available(macOS 14.0, *))
		cfg.preservesAspectRatio = YES; /* letterbox instead of stretching */

	_scStream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:_capture];
	NSError *addErr = nil;
	if (![_scStream addStreamOutput:_capture
				   type:SCStreamOutputTypeScreen
		     sampleHandlerQueue:_captureQueue
				  error:&addErr]) {
		[self stopStreaming];
		[self updateStatus];
		[self alert:@"Screen capture failed" info:addErr.localizedDescription ?: @""];
		return;
	}
	__weak AppDelegate *weakSelf = self;
	[_scStream startCaptureWithCompletionHandler:^(NSError *err) {
		dispatch_async(dispatch_get_main_queue(), ^{
			AppDelegate *s = weakSelf;
			if (!s)
				return;
			s->_starting = NO;
			if (err) {
				[s stopStreaming];
				[s alert:@"Screen capture failed" info:err.localizedDescription];
			}
			[s updateStatus];
		});
	}];
	_timer = [NSTimer scheduledTimerWithTimeInterval:0.5
						  target:self
						selector:@selector(updateStatus)
						userInfo:nil
						 repeats:YES];
}

- (void)stopStreaming
{
	_starting = NO;
	[_timer invalidate];
	_timer = nil;
	[_capture detach]; /* no more frames into the engine, even if capture lingers */
	if (_scStream) {
		SCStream *s = _scStream;
		[s stopCaptureWithCompletionHandler:^(NSError *err) {
			(void)s; /* keep the stream alive until it has stopped */
			(void)err;
		}];
		_scStream = nil;
	}
	_capture = nil;
	if (_engine) {
		stream_stop(_engine);
		_engine = NULL;
	}
	if (_activity) {
		[NSProcessInfo.processInfo endActivity:_activity];
		_activity = nil;
	}
}

- (void)updateStatus
{
	BOOL running = _engine != NULL || _demo;
	_startButton.title = running ? @"Stop Streaming" : @"Start Streaming";
	_displayPopup.enabled = _bitratePopup.enabled = _fpsPopup.enabled = !running;

	NSColor *color = NSColor.tertiaryLabelColor;
	NSString *status = @"Not streaming", *detail = @"Choose a display and press Start Streaming.", *stats = @"";
	if (running) {
		stream_stats st;
		if (_demo) {
			memset(&st, 0, sizeof(st));
			st.status = GOGGLES_STREAMING;
			snprintf(st.detail, sizeof(st.detail), "DJI Goggles 2 (E3T ZV900 AC)");
			st.fps = 60;
			st.mbps = 9.8;
		} else {
			stream_get_stats(_engine, &st);
		}
		NSString *d = [NSString stringWithUTF8String:st.detail] ?: @"";
		switch (st.status) {
		case GOGGLES_STOPPED:
		case GOGGLES_SEARCHING:
			color = NSColor.systemGrayColor;
			status = @"Waiting for goggles";
			detail = @"Connect them with a USB-A to USB-C data cable.";
			break;
		case GOGGLES_CONNECTING:
			color = NSColor.systemYellowColor;
			status = @"Connecting…";
			detail = @"Talking to the goggles.";
			break;
		case GOGGLES_WAITING_VF:
			color = NSColor.systemOrangeColor;
			status = @"Open DJI Virtual Flight";
			detail = @"On the goggles: More → DJI Virtual Flight.";
			break;
		case GOGGLES_STREAMING:
			color = NSColor.systemGreenColor;
			status = @"Streaming";
			detail = d.length ? d : @"Goggles connected.";
			stats = [NSString stringWithFormat:@"%.0f fps · %.1f Mbit/s · %llu frames dropped", st.fps,
							   st.mbps, (unsigned long long)st.frames_dropped];
			break;
		}
	}
	_dot.layer.backgroundColor = color.CGColor;
	_statusLabel.stringValue = status;
	_detailLabel.stringValue = detail;
	_statsLabel.stringValue = stats; /* kept visible (maybe empty) so the box doesn't change height */
}
@end

int main(int argc, const char *argv[])
{
	(void)argc;
	(void)argv;
	@autoreleasepool {
		NSApplication *app = NSApplication.sharedApplication;
		static AppDelegate *delegate;
		delegate = [AppDelegate new];
		app.delegate = delegate;
		[app setActivationPolicy:NSApplicationActivationPolicyRegular];
		[app run];
	}
	return 0;
}
