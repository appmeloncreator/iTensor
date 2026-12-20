/*
 * Screen recording, in backboardd: the scaler an iPhone has and this phone does not (AppleM2ScalerCSCDriver), which copies
 * every composed frame into the recording's buffer. OneiOS's stand-in on the processor, oneios/ScreenRecord.inc (MIT).
 *
 * Two settings go with it:
 *  - com.apple.coremedia.plist, wirelessdisplay_max_count: with 0 MediaToolbox makes no virtual display, and replayd waits
 *    for one for good;
 *  - FeatureFlags/Domain/ReplayKit.plist, recordingHEVC off: H.264 is the encoder that is fast enough here.
 * The copier's lock of the frame waits for the GPU (drivers/iokit/MiniIOSurface.cpp, surfaceSyncWithMali).
 *
 * Addresses are iOS 27.2 (24B119), iPhone12,1's shared cache; each is checked against the instruction that uses it first.
 */
/* CA::ScalerUtil::get_io_service()'s token and value, and the three places that use the value */
#define ONEIOS_SCREENREC_ALWAYS 1
#define ONEIOS_HOOKS_TARGET "iPhone12,1-24B119"
#define ONEIOS_CA_RENDER_SERVER_START 0x1845ce544ull
#define ONEIOS_CA_SCALER_TOKEN 0x1edec5ea0ull
#define ONEIOS_CA_SCALER_VALUE 0x1edec5ea8ull
#define ONEIOS_CA_SCALER_CHECKS \
	{0x184434d14, 0xb034d494}, {0x184434d18, 0xb90eaa80}, {0x1844b5acc, 0x9034d088}, {0x1844b5ad0, 0xb94ea908}, \
	{0x1846a8dac, 0xb034c0e8}, {0x1846a8db0, 0xb94ea908}
#include "oneios/ScreenRecord.inc"
