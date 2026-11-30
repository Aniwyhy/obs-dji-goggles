/*
 * Draws the app icon (1024x1024 PNG): FPV goggles on a blue gradient with
 * a "stream" coming in. Regenerate the committed icons with app/icon/make_icons.sh.
 *   clang -fobjc-arc -framework AppKit make_icon.m -o make_icon && ./make_icon out.png
 */
#import <AppKit/AppKit.h>

int main(int argc, const char *argv[])
{
	@autoreleasepool {
		if (argc < 2)
			return 2;
		const CGFloat S = 1024;
		NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
										 pixelsWide:(NSInteger)S
										 pixelsHigh:(NSInteger)S
									      bitsPerSample:8
									    samplesPerPixel:4
										   hasAlpha:YES
										   isPlanar:NO
									     colorSpaceName:NSCalibratedRGBColorSpace
										bytesPerRow:0
									       bitsPerPixel:0];
		NSGraphicsContext *gc = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
		[NSGraphicsContext saveGraphicsState];
		NSGraphicsContext.currentContext = gc;
		[[NSColor clearColor] set];
		NSRectFill(NSMakeRect(0, 0, S, S));

		/* rounded-square background (macOS icon grid: 824pt body, 100pt margin) */
		NSRect body = NSMakeRect(100, 100, 824, 824);
		NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:body xRadius:185 yRadius:185];
		NSShadow *sh = [NSShadow new];
		sh.shadowColor = [NSColor colorWithWhite:0 alpha:0.35];
		sh.shadowBlurRadius = 24;
		sh.shadowOffset = NSMakeSize(0, -10);
		[NSGraphicsContext saveGraphicsState];
		[sh set];
		[[NSColor blackColor] set];
		[bg fill];
		[NSGraphicsContext restoreGraphicsState];
		NSGradient *grad = [[NSGradient alloc]
			initWithStartingColor:[NSColor colorWithCalibratedRed:0.10 green:0.55 blue:0.98 alpha:1]
				  endingColor:[NSColor colorWithCalibratedRed:0.20 green:0.16 blue:0.62 alpha:1]];
		[grad drawInBezierPath:bg angle:-60];

		/* incoming stream: three arcs above the goggles */
		[[NSColor colorWithWhite:1 alpha:0.9] set];
		for (int i = 0; i < 3; i++) {
			CGFloat r = 70 + i * 62;
			NSBezierPath *arc = [NSBezierPath bezierPath];
			[arc appendBezierPathWithArcWithCenter:NSMakePoint(512, 560)
							radius:r
						    startAngle:52
						      endAngle:128];
			arc.lineWidth = 34;
			arc.lineCapStyle = NSLineCapStyleRound;
			[[NSColor colorWithWhite:1 alpha:0.95 - i * 0.22] set];
			[arc stroke];
		}

		/* goggles: a wide rounded body with two lenses */
		NSRect gog = NSMakeRect(222, 300, 580, 250);
		NSBezierPath *g = [NSBezierPath bezierPathWithRoundedRect:gog xRadius:110 yRadius:110];
		[[NSColor whiteColor] set];
		[g fill];
		/* nose cut-out */
		NSBezierPath *nose = [NSBezierPath bezierPath];
		[nose moveToPoint:NSMakePoint(452, 300)];
		[nose curveToPoint:NSMakePoint(572, 300)
		     controlPoint1:NSMakePoint(470, 380)
		     controlPoint2:NSMakePoint(554, 380)];
		[nose closePath];
		[[NSColor colorWithCalibratedRed:0.16 green:0.30 blue:0.80 alpha:1] set];
		[NSGraphicsContext saveGraphicsState];
		[g addClip];
		[grad drawInBezierPath:nose angle:-60];
		[NSGraphicsContext restoreGraphicsState];
		/* lenses */
		NSColor *lens = [NSColor colorWithCalibratedRed:0.12 green:0.20 blue:0.45 alpha:1];
		[lens set];
		[[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(272, 350, 190, 150) xRadius:62 yRadius:62] fill];
		[[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(562, 350, 190, 150) xRadius:62 yRadius:62] fill];
		/* lens glints */
		[[NSColor colorWithWhite:1 alpha:0.35] set];
		[[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(300, 440, 60, 32)] fill];
		[[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(590, 440, 60, 32)] fill];
		/* strap stubs */
		[[NSColor colorWithWhite:1 alpha:0.85] set];
		[[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(180, 385, 60, 80) xRadius:20 yRadius:20] fill];
		[[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(784, 385, 60, 80) xRadius:20 yRadius:20] fill];

		[NSGraphicsContext restoreGraphicsState];
		NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
		return [png writeToFile:@(argv[1]) atomically:YES] ? 0 : 1;
	}
}
