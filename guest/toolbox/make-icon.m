/* make-icon.m OUT.png: the app icon at 1024 px, the menu bar symbol in white on a blue squircle (Big Sur grid:
 * 824 px body, 100 px margin). build.sh turns it into AppIcon.icns. */
#import <AppKit/AppKit.h>

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc != 2)
			return 2;
		NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:1024 pixelsHigh:1024
			bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
		[NSGraphicsContext saveGraphicsState];
		NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
		NSRect body = NSMakeRect(100, 100, 824, 824);
		NSBezierPath *squircle = [NSBezierPath bezierPathWithRoundedRect:body xRadius:185 yRadius:185];
		NSGradient *g = [[NSGradient alloc] initWithStartingColor:[NSColor colorWithSRGBRed:0.36 green:0.55 blue:0.98 alpha:1]
			endingColor:[NSColor colorWithSRGBRed:0.13 green:0.27 blue:0.72 alpha:1]];
		[g drawInBezierPath:squircle angle:-90];
		NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:430 weight:NSFontWeightMedium]
			configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:NSColor.whiteColor]];
		NSImage *sym = [[NSImage imageWithSystemSymbolName:@"wrench.and.screwdriver" accessibilityDescription:nil]
			imageWithSymbolConfiguration:cfg];
		NSSize s = sym.size;
		[sym drawInRect:NSMakeRect(512 - s.width / 2, 512 - s.height / 2, s.width, s.height)];
		[NSGraphicsContext restoreGraphicsState];
		NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
		return [png writeToFile:@(argv[1]) atomically:YES] ? 0 : 1;
	}
}
