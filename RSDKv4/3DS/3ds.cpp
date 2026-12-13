#include "3ds.hpp"
#include <cstring>
#include <stdlib.h>
#include <cstdio>
#include <tremor/ivorbisfile.h>
#include <malloc.h>

extern int fileBufferLimit; // Reader.cpp

#ifdef BUILD_SONIC_1
#include "splash_sonic1.h"
#include "overlay_sonic1.h"
#else
#include "splash_sonic2.h"
#include "overlay_sonic2.h"
#endif

// Bottom screen: shows a picture by default; touching the screen toggles it with the text log.
// The log console draws into logBuf (never straight onto the screen), so the text is kept while the
// picture is shown and comes back intact.
#define BOTTOM_PIXELS (320 * 240)
static PrintConsole logConsole;
static u16 *logBuf        = NULL;
static bool overlayActive = false; // false: the bottom screen is not ours (software renderer in 320px mode)
static bool showImage     = true;

static void n3ds_PresentBottom()
{
	if (!overlayActive || !logBuf)
		return;

	u16 *fb = (u16 *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
	memcpy(fb, showImage ? (const void *)OVERLAY_DATA : (const void *)logBuf, BOTTOM_PIXELS * sizeof(u16));
	GSPGPU_FlushDataCache(fb, BOTTOM_PIXELS * sizeof(u16));
}

//system

// The engine's static data is ~26MB, which leaves ~36MB on an Old 3DS (64MB mode). libctru splits that
// equally between the normal heap (sfx, music, stage data) and the linear heap (GPU textures, audio buffers),
// but the linear heap only needs ~10MB (4 palette textures of 2MB + buffers): give the rest to the normal heap.
extern "C" {
u32 __ctru_linear_heap_size = 10 * 1024 * 1024;
extern u32 __ctru_heap_size;
}

unsigned n3ds_HeapUsedKB()
{
	struct mallinfo mi = mallinfo();
	return (unsigned)((unsigned)mi.uordblks >> 10);
}

unsigned n3ds_HeapTotalKB() { return (unsigned)(__ctru_heap_size >> 10); }

static bool traceEnabled = true;
static bool loadingScreen = false; // while true the bottom screen shows the "loading" message, so the trace is not printed there

#define APP_VERSION_STR "0.0.1"
#ifdef BUILD_SONIC_1
#define TRACE_PATH "sdmc:/3ds/rsdk_trace_s01.txt"
#define GAME_NAME  "Sonic the Hedgehog 1"
#else
#define TRACE_PATH "sdmc:/3ds/rsdk_trace_s02.txt"
#define GAME_NAME  "Sonic the Hedgehog 2"
#endif

#define TRACE_RING_SIZE (16 * 1024)
static char traceRing[TRACE_RING_SIZE];
static volatile size_t traceHead = 0, traceTail = 0;
static LightLock traceLock, traceFileLock;
static volatile bool traceStop = false;

void n3ds_Trace(const char *msg, ...)
{
	if (!traceEnabled)
		return;

	char buf[0x200];
	va_list args;
	va_start(args, msg);
	vsnprintf(buf, sizeof(buf), msg, args);
	va_end(args);

	if (!loadingScreen && !(overlayActive && showImage)) // console text only while the log view is shown (printing is slow)
		printf("%s\n", buf);

	// Lines go to a RAM buffer; a low-priority thread appends them to the SD card. Opening and closing
	// the file on every call took 70-100 ms each time, which showed up as a stutter every few seconds.
	size_t len = strlen(buf);
	LightLock_Lock(&traceLock);
	for (size_t i = 0; i <= len; ++i) {
		size_t next = (traceHead + 1) % TRACE_RING_SIZE;
		if (next == traceTail)
			break; // full: drop the rest of the line rather than block the game
		traceRing[traceHead] = (i < len) ? buf[i] : '\n';
		traceHead            = next;
	}
	LightLock_Unlock(&traceLock);
}

// Writes everything buffered so far to the SD card (safe to call from any thread).
void n3ds_TraceFlush()
{
	static char out[TRACE_RING_SIZE];
	LightLock_Lock(&traceFileLock);

	LightLock_Lock(&traceLock);
	size_t n = 0;
	while (traceTail != traceHead)
	{
		out[n++]  = traceRing[traceTail];
		traceTail = (traceTail + 1) % TRACE_RING_SIZE;
	}
	LightLock_Unlock(&traceLock);

	if (n) {
		FILE *f = fopen(TRACE_PATH, "a");
		if (f) {
			fwrite(out, 1, n, f);
			fclose(f);
		}
	}
	LightLock_Unlock(&traceFileLock);
}

static void _n3ds_TraceThread(void *arg)
{
	while (!traceStop) {
		svcSleepThread(250000000LL); // 0.25 s
		n3ds_TraceFlush();
	}
}

void n3ds_Init()
{
	LightLock_Init(&traceLock);
	LightLock_Init(&traceFileLock);
	srand(time(0));
	osSetSpeedupEnable(true);
	cfguInit();

	// Let the app use part of the second CPU core. On Old 3DS / 2DS this is where the audio
	// (Ogg decoding + mixing) runs, leaving core 0 for the game itself.
	APT_SetAppCpuTimeLimit(30);

	gfxInitDefault();

	// Switches for finding problems without rebuilding: create these empty files on the SD card.
	//   sdmc:/3ds/rsdk_nooverlay : bottom screen shows the plain log, as before the picture was added
	//   sdmc:/3ds/rsdk_notrace   : no debug trace at all
	bool noOverlay = access("sdmc:/3ds/rsdk_nooverlay", F_OK) == 0;
	traceEnabled   = access("sdmc:/3ds/rsdk_notrace", F_OK) != 0;
	// sdmc:/3ds/rsdk_oldio : read files the old way (8KB buffer), for comparing against the faster loading
	if (access("sdmc:/3ds/rsdk_oldio", F_OK) == 0)
		fileBufferLimit = 0x2000;

	logBuf = noOverlay ? NULL : (u16 *)calloc(BOTTOM_PIXELS, sizeof(u16));
	consoleInit(GFX_BOTTOM, &logConsole);
	if (logBuf) {
		logConsole.frameBuffer = logBuf; // text goes to the buffer, n3ds_PresentBottom() copies it to the screen
		overlayActive          = true;
		showImage              = true;
		n3ds_PresentBottom();
	}
	gfxSetWide(false);

	{
		FILE *f = fopen(TRACE_PATH, "w"); // new run, new trace
		if (f) fclose(f);
	}
	if (overlayActive) {
		// "loading" message until the engine reaches its main loop
		loadingScreen = true;
		showImage     = false;
		consoleClear();
		printf("\n\n\n\n\n\n\n\n\n    %s\n    v%s\n\n    Cargando, por favor espera...\n    Loading, please wait...\n", GAME_NAME, APP_VERSION_STR);
		n3ds_PresentBottom();
	}
	if (traceEnabled) {
		s32 prio = 0x30;
		svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
		threadCreate(_n3ds_TraceThread, NULL, 16 * 1024, prio + 2, -1, true); // lower priority than the game: runs while it waits for the GPU
	}
	n3ds_Trace("trace: %s v%s", GAME_NAME, APP_VERSION_STR);
	n3ds_Trace("trace: n3ds_Init ok (overlay %s). heap %u KB, linear free %u KB", overlayActive ? "on" : "off", n3ds_HeapTotalKB(), (unsigned)(linearSpaceFree() >> 10));

	//display splash screen
	memcpy(gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL), SPLASH_DATA, SPLASH_SIZE);
	gfxFlushBuffers();
	gfxSwapBuffers();
}

void n3ds_Exit()
{

}

bool n3ds_MainLoop()
{
	// while the log is visible, show what has been printed since (about 10 times per second)
	static int tick = 0;
	if (loadingScreen) {
		loadingScreen = false;
		consoleClear();
		showImage = true;
		n3ds_PresentBottom();
	}
	if (overlayActive && !showImage && ++tick >= 6) {
		tick = 0;
		n3ds_PresentBottom();
	}
	return aptMainLoop();
}


void* n3ds_CreateThread(void (*func)(void*), void* arg, int core)
{
	s32 prio = 0;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	return (void*)threadCreate(func, arg, 64*1024, prio-1, core, true);
}

static void _n3ds_WatchdogThread(void *arg)
{
	svcSleepThread(4000000000LL);
	n3ds_Trace("trace: watchdog: shutdown is stuck, terminating the process");
	n3ds_TraceFlush();
	svcExitProcess();
}

void n3ds_StartExitWatchdog()
{
	n3ds_CreateThread(_n3ds_WatchdogThread, NULL, CORE_ANY);
}

int n3ds_GetLanguage()
{
	u8 l;
	CFGU_GetSystemLanguage(&l);

	int ret = 0;

	switch (l)
	{
		case CFG_LANGUAGE_EN: ret = 0; break;
		case CFG_LANGUAGE_FR: ret = 1; break;
		case CFG_LANGUAGE_IT: ret = 2; break;
		case CFG_LANGUAGE_DE: ret = 3; break;
		case CFG_LANGUAGE_ES: ret = 4; break;
		//case CFG_LANGUAGE_JP: ret = 5; break;
		case CFG_LANGUAGE_PT: ret = 6; break;
		//case CFG_LANGUAGE_RU: ret = 7; break;
		//case CFG_LANGUAGE_KO: ret = 8; break;
		//case CFG_LANGUAGE_ZH: ret = 9; break;
		//case CFG_LANGUAGE_TW: ret = 10; break;
		default: ret = 0;
	};

	return ret;
}

void n3ds_Warning(const char *msg, ...)
{
	char buf[0x200];
	
    va_list args;
    va_start(args, msg);
    vsprintf(buf, msg, args);

	consoleClear();
	printf("\n!!! WARNING !!!\n\n");
	printf("%s\n", buf);
	printf("\n(A) - Continue\n");

	bool wasShowingImage = showImage;
	showImage = false; // a warning must be readable
	n3ds_PresentBottom();

	while (aptMainLoop()) {
		hidScanInput();
		if (hidKeysHeld() & KEY_A)
			break;
	}

	consoleClear();
	showImage = wasShowingImage;
	n3ds_PresentBottom();
}

//video
static int screen_w = 400;
static int screen_h = 240;
static int xoffset = 0;
static int game_w = 400;
static gfxScreen_t screen = GFX_TOP;

void n3ds_InitGraphics()
{
	gfxSetScreenFormat(screen, GSP_RGB565_OES);
}

void n3ds_ExitGraphics()
{
	gfxSetWide(false);
	gfxExit();
}

void n3ds_SetScreenWidth(int xsize)
{
	if (xsize > 400) {
		//800px mode
		gfxSetWide(true);
		screen_w = 800;
		screen = GFX_TOP;
	}
	else {
		//regular mode
		gfxSetWide(false);

		if (xsize > 320) {
			//top screen
			screen_w = 400;
			screen = GFX_TOP;
		}
		else {
			//bottom screen
			screen_w = 320;
			screen = GFX_BOTTOM;
			overlayActive = false;
			consoleClear();
			consoleInit(GFX_TOP, NULL);
		}
	}

	xoffset = (screen_w - xsize) / 2;
	game_w = xsize;

	gfxSetScreenFormat(screen, GSP_RGB565_OES);
	//clear garbage from borders
	gfxSwapBuffers();
	u8* fb = gfxGetFramebuffer(screen, GFX_LEFT, 0, 0);
	memset(fb, 0, screen_w*screen_h*2);
}

void n3ds_CopyFrameBuffer(Uint16* pixels, bool vsync)
{
	Uint16* fb = (Uint16*)gfxGetFramebuffer(screen, GFX_LEFT, 0, 0);

	for (int y = 0; y < screen_h; y++) {
		for (int x = 0; x < game_w; x++) {
			fb[((x+xoffset) * screen_h) + (screen_h-y-1)] = *pixels++;
		}
	}

	gfxSwapBuffers();
	if (vsync)
		gspWaitForVBlank();
}

//audio
#pragma pack(push,1)
typedef struct
{
	unsigned int ChunkID;
	unsigned int ChunkSize;
	unsigned int Format;
	unsigned int Subchunk1ID;
	unsigned int Subchunk1Size;
	unsigned short AudioFormat;
	unsigned short NumChannels;
	unsigned int SampleRate;
	unsigned int ByteRate;
	unsigned short BlockAlign;
	unsigned short BitsPerSample;
	unsigned int Subchunk2ID;
	unsigned int Subchunk2Size;
} WAVHeader;
#pragma pack(push,0)

#define BUF_SIZE (8192)
#define NDSP_NUM_CHANNELS 3 // number of queued wave buffers
static ndspWaveBuf waveBuf[NDSP_NUM_CHANNELS];
static volatile bool audioEnabled = false;
static volatile bool audioLock = false;
static volatile unsigned char fillBlock = 0;
static void (*processAudio) (void*, uint8_t*, int) = NULL;
static Thread threadID;
static Handle threadRequest;

static void _n3ds_AudioCallback(void *const arg)
{
	if (!audioEnabled)
		return;

	svcSignalEvent(threadRequest);
}

static void _n3ds_AudioThread(void* arg)
{
	ndspChnReset(0);
	ndspChnSetInterp(0, NDSP_INTERP_NONE);
	ndspChnSetRate(0, 44100);
	ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);

	for (int i = 0; i < NDSP_NUM_CHANNELS; i++) {
		waveBuf[i].data_vaddr = (uint8_t*)linearAlloc(BUF_SIZE);
		waveBuf[i].nsamples = BUF_SIZE / 2 / 2;
		waveBuf[i].looping = false;
		waveBuf[i].status = NDSP_WBUF_DONE;
	}

	svcCreateEvent(&threadRequest, RESET_ONESHOT);
	ndspSetCallback(_n3ds_AudioCallback, NULL);

	while (audioEnabled)
	{
		if (audioLock == false && waveBuf[fillBlock].status == NDSP_WBUF_DONE)
		{
			processAudio(NULL, (uint8_t*)waveBuf[fillBlock].data_vaddr, BUF_SIZE);

			DSP_FlushDataCache(waveBuf[fillBlock].data_vaddr, BUF_SIZE);
			ndspChnWaveBufAdd(0, &waveBuf[fillBlock]);

			fillBlock = (fillBlock + 1) % NDSP_NUM_CHANNELS;
		}

		svcWaitSynchronization(threadRequest, UINT64_MAX);
    	svcClearEvent(threadRequest);
	}

	svcCloseHandle(threadRequest);

	for (int i = 0; i < NDSP_NUM_CHANNELS; i++)
		linearFree((uint8_t*)waveBuf[i].data_vaddr);
	audioEnabled = false;
}

int n3ds_InitAudio()
{
	if (ndspInit()) {
		char dsppath[] = "sdmc:/3ds/dspfirm.cdc";
		if (access(dsppath, F_OK) != 0)
			n3ds_Warning("ndspInit() failed.\n'%s' was not found.\nThere will be no audio.\n", dsppath);
		else			
			n3ds_Warning("ndspInit() failed for an unknown reason.\nThere will be no audio.\n");

		return 0;
	}	

	return 1;
}

void n3ds_ExitAudio()
{
	n3ds_Trace("trace: n3ds_ExitAudio");
	if (audioEnabled) {
		audioEnabled = false;
		svcSignalEvent(threadRequest);
		threadJoin(threadID, 1000000000ULL); // never wait forever
		//Threads are freed automatically. Freeing them manually results in an illegal write and/or program freeze.
		//threadFree(threadID);
	}	

	ndspExit();
}

void n3ds_LockAudio()
{
	audioLock = true;
}

void n3ds_UnlockAudio()
{
	audioLock = false;
}

bool n3ds_SetAudioProcess(void (*proc)(void*, uint8_t*, int))
{
	processAudio = proc;	
	audioEnabled = true;
	// prefer the system core (see n3ds_Init), fall back to the app core if it isn't available
	threadID = (Thread)n3ds_CreateThread(_n3ds_AudioThread, NULL, CORE_SYSTEM);
	if (threadID == NULL)
		threadID = (Thread)n3ds_CreateThread(_n3ds_AudioThread, NULL, CORE_ANY);
	if (threadID == NULL)
		audioEnabled = false;
	n3ds_Trace("trace: audio thread %s", audioEnabled ? "started" : "FAILED");

	return audioEnabled;
}

Sint16* n3ds_LoadWavMem(void* fileBuf, size_t size, size_t* len)
{
	Sint16* out = NULL;
	FILE* src = fmemopen(fileBuf, size, "rb");

	if (src == NULL)
		return NULL;

	//
	WAVHeader wh;
	fread(&wh, 1, sizeof(WAVHeader), src);

	if (wh.NumChannels == 1)
	{
		if (wh.BitsPerSample == 8)
		{
			out = (Sint16*)malloc(wh.Subchunk2Size * 2 * 2);
			if (!out) { n3ds_Trace("trace: out of memory (wav %u bytes), heap %u KB", (unsigned)wh.Subchunk2Size * 4, n3ds_HeapUsedKB()); fclose(src); return NULL; }
			*len = wh.Subchunk2Size * 2 * 2 / sizeof(Sint16);
			
			char b;
			for (int i = 0; i < wh.Subchunk2Size; i++)
			{
				fread(&b, 1, 1, src);
				out[i*2] = (b-128) << 8;
				out[i*2+1] = (b-128) << 8;
			}				
		}
		else if (wh.BitsPerSample == 16)
		{
			out = (Sint16*)malloc(wh.Subchunk2Size * 2);
			if (!out) { n3ds_Trace("trace: out of memory (wav %u bytes), heap %u KB", (unsigned)wh.Subchunk2Size * 2, n3ds_HeapUsedKB()); fclose(src); return NULL; }
			*len = wh.Subchunk2Size * 2 / sizeof(Sint16);
			
			Sint16 b;
			for (int i = 0; i < wh.Subchunk2Size/sizeof(Sint16); i++)
			{				
				fread(&b, sizeof(Sint16), 1, src);
				out[i*2] = b;
				out[i*2+1] = b;
			}
		}
	}
	else if (wh.NumChannels == 2)
	{
		if (wh.BitsPerSample == 8)
		{
			printf("2 channel 8-bit wavs currently unimplemented\n");
		}
		else if (wh.BitsPerSample == 16)
		{
			out = (Sint16*)malloc(wh.Subchunk2Size);
			if (!out) { n3ds_Trace("trace: out of memory (wav %u bytes), heap %u KB", (unsigned)wh.Subchunk2Size, n3ds_HeapUsedKB()); fclose(src); return NULL; }
			*len = wh.Subchunk2Size / sizeof(Sint16);
			fread(out, 1, wh.Subchunk2Size, src);
		}
	}

	fclose(src);
	return out;
}

Sint16* n3ds_LoadOggMem(void* fileBuf, size_t size, size_t* len)
{
	Sint16* out = NULL;

	OggVorbis_File vf;
    int error = ov_open(fmemopen(fileBuf, size, "rb"), &vf, NULL, 0);
    if (error != 0) {
        ov_clear(&vf);
        printf("n3ds_LoadOggMem - ov_open failed\n");
        return NULL;
    }

    vorbis_info *vinfo;
    vinfo = ov_info(&vf, -1);
    int   channels = vinfo->channels;
    long  samples  = (long)ov_pcm_total(&vf, -1);
    uint  audioLen = (Uint32)(samples * channels * 2);
    char* audioBuf = (char*)malloc(audioLen);
    if (audioBuf == NULL) {
        n3ds_Trace("trace: out of memory (ogg %u bytes), heap %u KB", (unsigned)audioLen, n3ds_HeapUsedKB());
        ov_clear(&vf);
        return NULL;
    }
    
    char* buf = audioBuf;
    long toRead = audioLen;
    long read = 0;
    int bitstream = -1;

    do {
        read = ov_read(&vf, buf, toRead, &bitstream);

        buf    += read;
        toRead -= read;
    }
    while (read > 0);
    
    ov_clear(&vf);
    
    if (channels == 1) {
    	//convert mono to dual mono
        Sint16* convert = (Sint16*)malloc(audioLen * sizeof(Sint16));
        if (convert == NULL) {
            n3ds_Trace("trace: out of memory (ogg mono, %u bytes)", (unsigned)(audioLen * sizeof(Sint16)));
            free(audioBuf);
            return NULL;
        }
        Sint16* in = (Sint16*)audioBuf;
        for (int i = 0; i < audioLen / sizeof(Sint16); i++) {
            convert[i*2]   = in[i];
            convert[i*2+1] = in[i];
        }
        free(audioBuf);

         out = convert;
        *len = audioLen * 2 / sizeof(Sint16);
    }
    else {
         out = (Sint16*)audioBuf;
        *len = audioLen / sizeof(Sint16);
    }

    return out;
}

//input
static u32 kDown = 0;

static u32 buttons[] = {
	KEY_A, 		//0
	KEY_B,		//1
	KEY_Y,		//2
	KEY_X,		//3
	KEY_SELECT,	//4
	KEY_TOUCH,	//5
	KEY_START,	//6
	0,			//7
	0,			//8
	KEY_L,		//9
	KEY_R,		//10
	KEY_UP,		//11
	KEY_DOWN,	//12
	KEY_LEFT,	//13
	KEY_RIGHT,	//14
	0,			//15
	KEY_ZL,		//16
	KEY_ZR		//17
};

void n3ds_ScanInput()
{
	hidScanInput();
	if (overlayActive && (hidKeysDown() & KEY_TOUCH)) {
		showImage = !showImage;
		n3ds_PresentBottom();
	}
	kDown = hidKeysHeld();
}

bool n3ds_GetButtonDown(int btn)
{
	if (btn < 0 || btn > 17)
		return false;

	return (kDown & buttons[btn]);
}