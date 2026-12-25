//
// kernel.cpp - Circle Bare-Metal Platform Implementation for Eternal VM on RPi 5
//
#include "kernel.h"
#include <circle/memory.h>
#include <circle/machineinfo.h>
#include <circle/synchronize.h>
#include <circle/string.h>
#include <circle/util.h>
#include <assert.h>

extern "C" {
#include "xz_config.h"
}

static const char FromEternal[] = "eternal-rpi5";

#define SD_DRIVE                "SD:"
#define SD_RAW_CAPSULE_PATH     "SD:/vmlinux.bootimage"
#define SD_XZ_CAPSULE_PATH      "SD:/vmlinux.bootimage.xz"

// Fallback UTC timestamp (2026-12-23T06:00:00Z) when no external RTC is set
#define DEFAULT_BASE_EPOCH_SEC  1798005600ULL

extern "C" void *xz_high_alloc(size_t size)
{
	return CMemorySystem::HeapAllocate(size, HEAP_HIGH);
}

extern "C" void xz_high_free(void *ptr)
{
	if (ptr != nullptr)
	{
		CMemorySystem::HeapFree(ptr);
	}
}

static inline u64 ReadCntPct(void)
{
	u64 val;
	asm volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(val) :: "memory");
	return val;
}

static inline u64 ReadCntFrq(void)
{
	u64 val;
	asm volatile("mrs %0, cntfrq_el0" : "=r"(val));
	return val;
}

// Safe 64-bit aligned copy into Device-nGnRE framebuffer memory on AArch64
static inline void CopyAligned64ToDevice(void *dst, const uint64_t *src, size_t numQwords)
{
	volatile uint64_t *d = reinterpret_cast<volatile uint64_t *>(dst);
	for (size_t i = 0; i < numQwords; i++)
	{
		d[i] = src[i];
	}
}

CKernel *CKernel::s_pThis = nullptr;

CKernel::CKernel(void)
:	m_Screen(m_Options.GetWidth(), m_Options.GetHeight()),
	m_Serial(nullptr), // Polling mode allows dynamic baudrate switching for fast UART upload
	m_Timer(&m_Interrupt),
	m_Logger(m_Options.GetLogLevel(), &m_Timer),
	m_CPUThrottle(CPUSpeedMaximum),
	m_USBHCI(&m_Interrupt, &m_Timer, TRUE),
	m_EMMC(&m_Interrupt, &m_Timer, &m_ActLED),
	m_bMounted(FALSE),
	m_pHWFB(nullptr),
	m_nHWWidth(0),
	m_nHWHeight(0),
	m_nHWPitch(0),
	m_nHWDepth(0),
	m_nScale(1),
	m_nOffsetX(0),
	m_nOffsetY(0),
	m_pShadowFB(nullptr),
	m_nCntFrq(54000000ULL),
	m_nBootCntPct(0),
	m_nBaseEpochSec(DEFAULT_BASE_EPOCH_SEC),
	m_pKeyboard(nullptr),
	m_PrevModifiers(0),
	m_AnsiEscState(0),
	m_nAnsiEscTickMs(0),
	m_nScancodeHead(0),
	m_nScancodeTail(0)
{
	s_pThis = this;
	memset(m_PrevRawKeys, 0, sizeof(m_PrevRawKeys));
	m_ActLED.Blink(3);
}

CKernel::~CKernel(void)
{
	s_pThis = nullptr;
}

boolean CKernel::Initialize(void)
{
	boolean bOK = TRUE;

	if (bOK)
	{
		bOK = m_Screen.Initialize();
	}

	if (bOK)
	{
		bOK = m_Serial.Initialize(115200);
	}

	if (bOK)
	{
		// Log to serial so boot logs are always captured on UART while keeping screen clean
		bOK = m_Logger.Initialize(&m_Serial);
	}

	if (bOK)
	{
		bOK = m_Interrupt.Initialize();
	}

	if (bOK)
	{
		bOK = m_Timer.Initialize();
	}

	if (bOK)
	{
		m_CPUThrottle.SetSpeed(CPUSpeedMaximum, TRUE);
	}

	if (bOK)
	{
		bOK = m_USBHCI.Initialize();
	}

	if (bOK)
	{
		bOK = m_EMMC.Initialize();
	}

	InitClock();
	xz_crc32_init();

	return bOK;
}

void CKernel::InitClock(void)
{
	m_nCntFrq = ReadCntFrq();
	if (m_nCntFrq == 0)
	{
		m_nCntFrq = 54000000ULL;
	}
	m_nBootCntPct = ReadCntPct();

	unsigned timerTime = m_Timer.GetTime();
	if (timerTime > 1700000000U)
	{
		m_nBaseEpochSec = timerTime;
	}
	else
	{
		m_nBaseEpochSec = DEFAULT_BASE_EPOCH_SEC;
	}
}

void CKernel::UpdateVMClock(int32_t *clock_slots) const
{
	u64 elapsedTicks = ReadCntPct() - m_nBootCntPct;
	u64 elapsedSec   = elapsedTicks / m_nCntFrq;
	u64 remTicks     = elapsedTicks % m_nCntFrq;
	u32 nsec         = static_cast<u32>((remTicks * 1000000000ULL) / m_nCntFrq);
	u64 totalSec     = m_nBaseEpochSec + elapsedSec;

	clock_slots[0] = static_cast<int32_t>(static_cast<u32>(totalSec));
	clock_slots[1] = static_cast<int32_t>(static_cast<u32>(totalSec >> 32));
	clock_slots[2] = static_cast<int32_t>(nsec);
	clock_slots[3] = 0;
}

uint32_t CKernel::GetTicksMs(void) const
{
	u64 elapsedTicks = ReadCntPct() - m_nBootCntPct;
	return static_cast<uint32_t>((elapsedTicks * 1000ULL) / m_nCntFrq);
}

static void ScreenPrint(CScreenDevice &screen, const char *msg)
{
	screen.Write(msg, strlen(msg));
}

TShutdownMode CKernel::Run(void)
{
	CString Banner;
	Banner.Format(
		"=== Eternal Computer (ESI Subleq+ VM) on Raspberry Pi 5 ===\n"
		"CPU Clock : %u MHz | Low RAM: %lu MB | High RAM: %lu MB\n"
		"HDMI Mode : %ux%u (%u bpp, pitch %u)\n",
		m_CPUThrottle.GetClockRate() / 1000000U,
		static_cast<unsigned long>(CMemorySystem::GetLowMemSize() / MEGABYTE),
		static_cast<unsigned long>(CMemorySystem::GetHighMemSize() / MEGABYTE),
		m_Screen.GetFrameBuffer()->GetWidth(),
		m_Screen.GetFrameBuffer()->GetHeight(),
		m_Screen.GetFrameBuffer()->GetDepth(),
		m_Screen.GetFrameBuffer()->GetPitch());

	m_Logger.Write(FromEternal, LogNotice, "%s", (const char *)Banner);
	ScreenPrint(m_Screen, (const char *)Banner);

	// 1. Allocate 1.5 GiB VM memory + 1.6 MiB shadow framebuffer from High Heap (>= 1 GB)
	m_Logger.Write(FromEternal, LogNotice, "Allocating 1536 MB VM memory from High Heap...");
	ScreenPrint(m_Screen, "Allocating 1536 MB VM memory...\n");

	int32_t *mem = static_cast<int32_t *>(CMemorySystem::HeapAllocate(VM_MEM_BYTES, HEAP_HIGH));
	if (mem == nullptr)
	{
		m_Logger.Write(FromEternal, LogPanic, "Failed to allocate 1.5 GB VM RAM!");
		return ShutdownHalt;
	}
	memset(mem, 0, VM_MEM_BYTES);

	m_pShadowFB = static_cast<uint32_t *>(CMemorySystem::HeapAllocate(VM_FB_SIZE, HEAP_HIGH));
	if (m_pShadowFB != nullptr)
	{
		memset(m_pShadowFB, 0, VM_FB_SIZE);
	}

	// 2. Mount FAT32 SD card and load capsule (or receive over UART if not yet on SD)
	if (f_mount(&m_FileSystem, SD_DRIVE, 1) == FR_OK)
	{
		m_bMounted = TRUE;
		m_Logger.Write(FromEternal, LogNotice, "Mounted FAT filesystem on %s", SD_DRIVE);
	}
	else
	{
		m_Logger.Write(FromEternal, LogWarning, "Could not mount %s", SD_DRIVE);
	}

	if (!LoadCapsule(mem))
	{
		m_Logger.Write(FromEternal, LogError, "Capsule load failed; halting.");
		ScreenPrint(m_Screen, "ERROR: Capsule load failed.\n");
		return ShutdownHalt;
	}

	// Check for any already-attached USB keyboard before starting VM
	PollIO(TRUE);

	// 3. Switch HDMI screen to clean native graphics viewport & run VM!
	PrepareDisplayViewport();
	RenderFrameBuffer(reinterpret_cast<const uint32_t *>(&mem[VM_FB_WORD_OFFSET]), TRUE);

	m_Logger.Write(FromEternal, LogNotice,
		"Starting Eternal Subleq+ VM ( viewport %ux%u at +%u,+%u, scale %ux )...",
		VM_FB_WIDTH * m_nScale, VM_FB_HEIGHT * m_nScale,
		m_nOffsetX, m_nOffsetY, m_nScale);

	TVMCallbacks cb;
	cb.ctx          = this;
	cb.kb_poll      = &CKernel::CbKbPoll;
	cb.console_putc = &CKernel::CbConsolePutc;
	cb.update_clock = &CKernel::CbUpdateClock;
	cb.get_ticks_ms = &CKernel::CbGetTicksMs;
	cb.render_fb    = &CKernel::CbRenderFb;
	cb.poll_io      = &CKernel::CbPollIo;

	InitClock();
	eternal_vm_run(mem, &cb);

	m_Logger.Write(FromEternal, LogNotice, "Eternal VM halted cleanly (C == 0); rebooting...");
	return ShutdownReboot;
}

boolean CKernel::LoadCapsule(int32_t *mem)
{
	if (m_bMounted)
	{
		FILINFO finfo;
		if (f_stat(SD_RAW_CAPSULE_PATH, &finfo) == FR_OK && finfo.fsize > 4096)
		{
			if (LoadRawCapsuleFromSD(SD_RAW_CAPSULE_PATH, mem))
			{
				return TRUE;
			}
		}

		if (f_stat(SD_XZ_CAPSULE_PATH, &finfo) == FR_OK && finfo.fsize > 64)
		{
			if (LoadXzCapsuleFromSD(SD_XZ_CAPSULE_PATH, mem))
			{
				return TRUE;
			}
		}
	}

	m_Logger.Write(FromEternal, LogNotice,
		"No capsule found on SD card (%s or %s). Entering UART capsule upload mode...",
		SD_RAW_CAPSULE_PATH, SD_XZ_CAPSULE_PATH);
	ScreenPrint(m_Screen, "No capsule on SD card. Waiting for UART upload...\n");

	return ReceiveXzCapsuleOverUART(mem);
}

boolean CKernel::LoadRawCapsuleFromSD(const char *path, int32_t *mem)
{
	FIL file;
	if (f_open(&file, path, FA_READ | FA_OPEN_EXISTING) != FR_OK)
	{
		return FALSE;
	}

	size_t fileSize = static_cast<size_t>(f_size(&file));
	if (fileSize > VM_MEM_BYTES)
	{
		fileSize = VM_MEM_BYTES;
	}

	CString Msg;
	Msg.Format("Loading raw capsule %s (%lu bytes)...\n", path, static_cast<unsigned long>(fileSize));
	m_Logger.Write(FromEternal, LogNotice, "%s", (const char *)Msg);
	ScreenPrint(m_Screen, (const char *)Msg);

	const UINT chunkSize = 512 * 1024;
	u8 *staging = static_cast<u8 *>(CMemorySystem::HeapAllocate(chunkSize, HEAP_LOW));
	if (staging == nullptr)
	{
		f_close(&file);
		return FALSE;
	}

	uint32_t t0 = GetTicksMs();
	u8 *dst = reinterpret_cast<u8 *>(mem);
	size_t totalRead = 0;

	while (totalRead < fileSize)
	{
		UINT toRead = chunkSize;
		if (fileSize - totalRead < toRead)
		{
			toRead = static_cast<UINT>(fileSize - totalRead);
		}

		UINT bytesRead = 0;
		FRESULT res = f_read(&file, staging, toRead, &bytesRead);
		if (res != FR_OK || bytesRead == 0)
		{
			CMemorySystem::HeapFree(staging);
			f_close(&file);
			return FALSE;
		}

		memcpy(dst + totalRead, staging, bytesRead);
		totalRead += bytesRead;
	}

	CMemorySystem::HeapFree(staging);
	f_close(&file);

	uint32_t elapsed = GetTicksMs() - t0;
	m_Logger.Write(FromEternal, LogNotice,
		"Loaded raw capsule from SD: %lu bytes in %u ms",
		static_cast<unsigned long>(totalRead), elapsed);
	return (totalRead == fileSize);
}

boolean CKernel::LoadXzCapsuleFromSD(const char *path, int32_t *mem)
{
	FIL file;
	if (f_open(&file, path, FA_READ | FA_OPEN_EXISTING) != FR_OK)
	{
		return FALSE;
	}

	size_t xzSize = static_cast<size_t>(f_size(&file));
	CString Msg;
	Msg.Format("Loading compressed capsule %s (%lu bytes)...\n", path, static_cast<unsigned long>(xzSize));
	m_Logger.Write(FromEternal, LogNotice, "%s", (const char *)Msg);
	ScreenPrint(m_Screen, (const char *)Msg);

	u8 *xzBuf = static_cast<u8 *>(CMemorySystem::HeapAllocate(xzSize, HEAP_HIGH));
	if (xzBuf == nullptr)
	{
		f_close(&file);
		return FALSE;
	}

	const UINT chunkSize = 512 * 1024;
	u8 *staging = static_cast<u8 *>(CMemorySystem::HeapAllocate(chunkSize, HEAP_LOW));
	if (staging == nullptr)
	{
		CMemorySystem::HeapFree(xzBuf);
		f_close(&file);
		return FALSE;
	}

	uint32_t t0 = GetTicksMs();
	size_t totalRead = 0;
	while (totalRead < xzSize)
	{
		UINT toRead = chunkSize;
		if (xzSize - totalRead < toRead)
		{
			toRead = static_cast<UINT>(xzSize - totalRead);
		}

		UINT bytesRead = 0;
		FRESULT res = f_read(&file, staging, toRead, &bytesRead);
		if (res != FR_OK || bytesRead == 0)
		{
			CMemorySystem::HeapFree(staging);
			CMemorySystem::HeapFree(xzBuf);
			f_close(&file);
			return FALSE;
		}

		memcpy(xzBuf + totalRead, staging, bytesRead);
		totalRead += bytesRead;
	}

	CMemorySystem::HeapFree(staging);
	f_close(&file);

	uint32_t readMs = GetTicksMs() - t0;
	m_Logger.Write(FromEternal, LogNotice,
		"Read %lu XZ bytes from SD in %u ms; decompressing...",
		static_cast<unsigned long>(totalRead), readMs);
	ScreenPrint(m_Screen, "Decompressing XZ capsule into VM RAM...\n");

	boolean ok = DecompressXzBufferToMem(xzBuf, totalRead, mem);
	CMemorySystem::HeapFree(xzBuf);
	return ok;
}

boolean CKernel::DecompressXzBufferToMem(const u8 *xzBuf, size_t xzSize, int32_t *mem)
{
	uint32_t t0 = GetTicksMs();

	// Preallocate 64 MiB LZMA2 dictionary in High Heap
	struct xz_dec *dec = xz_dec_init(XZ_PREALLOC, 64U * 1024U * 1024U);
	if (dec == nullptr)
	{
		m_Logger.Write(FromEternal, LogError, "xz_dec_init failed");
		return FALSE;
	}

	struct xz_buf b;
	b.in       = xzBuf;
	b.in_pos   = 0;
	b.in_size  = xzSize;
	b.out      = reinterpret_cast<uint8_t *>(mem);
	b.out_pos  = 0;
	b.out_size = VM_MEM_BYTES;

	enum xz_ret ret = xz_dec_run(dec, &b);
	if (ret == XZ_UNSUPPORTED_CHECK)
	{
		// Stream uses CRC64; XZ_DEC_ANY_CHECK allows continuing in multi-call mode
		ret = xz_dec_run(dec, &b);
	}

	xz_dec_end(dec);

	if (ret != XZ_STREAM_END)
	{
		m_Logger.Write(FromEternal, LogError,
			"XZ decompression failed (ret=%d, in=%lu/%lu, out=%lu)",
			static_cast<int>(ret),
			static_cast<unsigned long>(b.in_pos),
			static_cast<unsigned long>(b.in_size),
			static_cast<unsigned long>(b.out_pos));
		return FALSE;
	}

	uint32_t crc = xz_crc32(reinterpret_cast<const uint8_t *>(mem), b.out_pos, 0);
	uint32_t elapsed = GetTicksMs() - t0;
	m_Logger.Write(FromEternal, LogNotice,
		"Decompressed capsule: %lu bytes (CRC32=0x%08x) in %u ms",
		static_cast<unsigned long>(b.out_pos), crc, elapsed);

	CString DoneMsg;
	DoneMsg.Format("Decompressed %lu MB (CRC32 0x%08x) in %u ms.\n",
		static_cast<unsigned long>(b.out_pos / (1024 * 1024)), crc, elapsed);
	ScreenPrint(m_Screen, (const char *)DoneMsg);
	return TRUE;
}

boolean CKernel::SaveBufferToSD(const char *path, const u8 *buf, size_t size)
{
	if (!m_bMounted)
	{
		return FALSE;
	}

	FIL file;
	if (f_open(&file, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
	{
		m_Logger.Write(FromEternal, LogError, "Cannot open %s for writing", path);
		return FALSE;
	}

	const UINT chunkSize = 256 * 1024;
	u8 *staging = static_cast<u8 *>(CMemorySystem::HeapAllocate(chunkSize, HEAP_LOW));
	if (staging == nullptr)
	{
		f_close(&file);
		return FALSE;
	}

	size_t writtenTotal = 0;
	while (writtenTotal < size)
	{
		UINT toWrite = chunkSize;
		if (size - writtenTotal < toWrite)
		{
			toWrite = static_cast<UINT>(size - writtenTotal);
		}

		memcpy(staging, buf + writtenTotal, toWrite);
		UINT bw = 0;
		FRESULT res = f_write(&file, staging, toWrite, &bw);
		if (res != FR_OK || bw != toWrite)
		{
			CMemorySystem::HeapFree(staging);
			f_close(&file);
			return FALSE;
		}
		writtenTotal += bw;
	}

	CMemorySystem::HeapFree(staging);
	f_sync(&file);
	f_close(&file);
	return TRUE;
}

static unsigned ParseDecU32(const char *&p)
{
	while (*p == ' ') p++;
	unsigned val = 0;
	while (*p >= '0' && *p <= '9')
	{
		val = val * 10U + static_cast<unsigned>(*p - '0');
		p++;
	}
	return val;
}

static uint32_t ParseHexU32(const char *&p)
{
	while (*p == ' ') p++;
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
	uint32_t val = 0;
	while (1)
	{
		char c = *p;
		if (c >= '0' && c <= '9')      val = (val << 4) | static_cast<uint32_t>(c - '0');
		else if (c >= 'a' && c <= 'f') val = (val << 4) | static_cast<uint32_t>(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') val = (val << 4) | static_cast<uint32_t>(c - 'A' + 10);
		else break;
		p++;
	}
	return val;
}

boolean CKernel::ReceiveXzCapsuleOverUART(int32_t *mem)
{
	char line[128];

	for (;;)
	{
		m_Serial.Initialize(115200);
		m_Serial.SetOptions(SERIAL_OPTION_ONLCR);
		const char *readyMsg = "\n[eternal-rpi5] CAPSULE_UPLOAD_READY\n";
		m_Serial.Write(readyMsg, strlen(readyMsg));

		// Read command line: UPLOAD_XZ <baud> <size> <crc32_hex>\n
		unsigned pos = 0;
		uint32_t promptStart = GetTicksMs();
		boolean gotLine = FALSE;

		while (GetTicksMs() - promptStart < 5000U)
		{
			u8 ch;
			if (m_Serial.Read(&ch, 1) == 1)
			{
				if (ch == '\n' || ch == '\r')
				{
					if (pos > 0)
					{
						line[pos] = '\0';
						gotLine = TRUE;
						break;
					}
				}
				else if (pos + 1 < sizeof(line))
				{
					line[pos++] = static_cast<char>(ch);
				}
			}
		}

		if (!gotLine || strncmp(line, "UPLOAD_XZ ", 10) != 0)
		{
			continue;
		}

		const char *p = line + 10;
		unsigned baud      = ParseDecU32(p);
		unsigned totalSize = ParseDecU32(p);
		uint32_t totalCrc  = ParseHexU32(p);

		if (baud < 115200U || baud > 4000000U || totalSize < 64U || totalSize > 128U * 1024U * 1024U)
		{
			const char *errMsg = "ERR_PARAMS\n";
			m_Serial.Write(errMsg, strlen(errMsg));
			continue;
		}

		CString Ack;
		Ack.Format("ACK_BAUD %u %u %08x\n", baud, totalSize, totalCrc);
		m_Serial.Write((const char *)Ack, Ack.GetLength());
		CTimer::SimpleMsDelay(30);

		// Switch UART to requested high-speed raw binary mode
		m_Serial.Initialize(baud);
		m_Serial.SetOptions(0);

		// Drain any line transition noise for 5 ms
		uint32_t drainStart = GetTicksMs();
		while (GetTicksMs() - drainStart < 5U)
		{
			u8 dummy[16];
			m_Serial.Read(dummy, sizeof(dummy));
		}

		// Wait up to 1200 ms for 8-byte "PING55AA" handshake at new baudrate
		const char expectedPing[8] = {'P','I','N','G','5','5','A','A'};
		unsigned matchIdx = 0;
		uint32_t pingDeadline = GetTicksMs() + 1200U;
		boolean pingOK = FALSE;

		while (GetTicksMs() < pingDeadline)
		{
			u8 b;
			if (m_Serial.Read(&b, 1) == 1)
			{
				if (b == static_cast<u8>(expectedPing[matchIdx]))
				{
					if (++matchIdx == 8)
					{
						pingOK = TRUE;
						break;
					}
				}
				else
				{
					matchIdx = (b == 'P') ? 1 : 0;
				}
			}
		}

		if (!pingOK)
		{
			// Fallback: loop will restore 115200 and re-announce CAPSULE_UPLOAD_READY
			continue;
		}

		m_Serial.Write("PONG55AA", 8);

		u8 *xzBuf = static_cast<u8 *>(CMemorySystem::HeapAllocate(totalSize, HEAP_HIGH));
		if (xzBuf == nullptr)
		{
			m_Serial.Write("E", 1);
			return FALSE;
		}

		// Receive framed chunks: "CHNK" + u32 offset + u32 len + u32 crc32 + payload
		boolean transferAborted = FALSE;
		size_t receivedTotal = 0;
		uint32_t lastScreenPct = 999;

		while (receivedTotal < totalSize)
		{
			u8 hdr[16];
			unsigned hdrGot = 0;
			uint32_t hdrDeadline = GetTicksMs() + 4000U;

			while (hdrGot < 16 && GetTicksMs() < hdrDeadline)
			{
				int r = m_Serial.Read(hdr + hdrGot, 16 - hdrGot);
				if (r > 0)
				{
					if (hdrGot == 0 && hdr[0] != 'C')
					{
						// Resync to 'C'
						continue;
					}
					hdrGot += static_cast<unsigned>(r);
				}
			}

			if (hdrGot < 16 || memcmp(hdr, "CHNK", 4) != 0)
			{
				// Drain 10 ms and NAK
				uint32_t tDrain = GetTicksMs();
				while (GetTicksMs() - tDrain < 10U)
				{
					u8 dump[64];
					m_Serial.Read(dump, sizeof(dump));
				}
				m_Serial.Write("N", 1);
				if (hdrGot == 0)
				{
					transferAborted = TRUE;
					break;
				}
				continue;
			}

			uint32_t offset   = get_le32(hdr + 4);
			uint32_t chunkLen = get_le32(hdr + 8);
			uint32_t chunkCrc = get_le32(hdr + 12);

			if (chunkLen == 0 || chunkLen > 65536U || offset + chunkLen > totalSize)
			{
				uint32_t tDrain = GetTicksMs();
				while (GetTicksMs() - tDrain < 15U)
				{
					u8 dump[64];
					m_Serial.Read(dump, sizeof(dump));
				}
				m_Serial.Write("N", 1);
				continue;
			}

			u8 *chunkDst = xzBuf + offset;
			uint32_t got = 0;
			uint32_t payloadDeadline = GetTicksMs() + 2000U;
			while (got < chunkLen && GetTicksMs() < payloadDeadline)
			{
				int r = m_Serial.Read(chunkDst + got, chunkLen - got);
				if (r > 0)
				{
					got += static_cast<uint32_t>(r);
				}
			}

			if (got != chunkLen || xz_crc32(chunkDst, chunkLen, 0) != chunkCrc)
			{
				uint32_t tDrain = GetTicksMs();
				while (GetTicksMs() - tDrain < 15U)
				{
					u8 dump[64];
					m_Serial.Read(dump, sizeof(dump));
				}
				m_Serial.Write("N", 1);
				continue;
			}

			if (offset + chunkLen > receivedTotal)
			{
				receivedTotal = offset + chunkLen;
			}

			m_Serial.Write("A", 1);

			uint32_t pct = static_cast<uint32_t>((receivedTotal * 100ULL) / totalSize);
			if (pct / 10 != lastScreenPct / 10)
			{
				lastScreenPct = pct;
				CString Prog;
				Prog.Format("UART Receive: %u%% (%lu / %u KB)\r",
					pct,
					static_cast<unsigned long>(receivedTotal / 1024),
					totalSize / 1024U);
				ScreenPrint(m_Screen, (const char *)Prog);
			}
		}

		if (transferAborted)
		{
			CMemorySystem::HeapFree(xzBuf);
			continue;
		}

		uint32_t calcFullCrc = xz_crc32(xzBuf, totalSize, 0);
		if (calcFullCrc != totalCrc)
		{
			m_Serial.Write("F", 1);
			CTimer::SimpleMsDelay(20);
			CMemorySystem::HeapFree(xzBuf);
			continue;
		}

		m_Serial.Write("D", 1);
		CTimer::SimpleMsDelay(30);

		// Restore standard 115200 UART console
		m_Serial.Initialize(115200);
		m_Serial.SetOptions(SERIAL_OPTION_ONLCR);

		ScreenPrint(m_Screen, "\nUART transfer complete! Caching capsule to SD card...\n");
		m_Logger.Write(FromEternal, LogNotice,
			"Received %u bytes over UART (CRC32=0x%08x). Saving to %s...",
			totalSize, calcFullCrc, SD_XZ_CAPSULE_PATH);

		if (SaveBufferToSD(SD_XZ_CAPSULE_PATH, xzBuf, totalSize))
		{
			m_Logger.Write(FromEternal, LogNotice, "Saved %s to SD card!", SD_XZ_CAPSULE_PATH);
			ScreenPrint(m_Screen, "Saved vmlinux.bootimage.xz to SD card!\n");
		}
		else
		{
			m_Logger.Write(FromEternal, LogWarning, "Could not save %s to SD card (continuing in RAM)", SD_XZ_CAPSULE_PATH);
		}

		boolean ok = DecompressXzBufferToMem(xzBuf, totalSize, mem);
		CMemorySystem::HeapFree(xzBuf);
		return ok;
	}
}

void CKernel::PrepareDisplayViewport(void)
{
	CBcmFrameBuffer *pFB = m_Screen.GetFrameBuffer();
	assert(pFB != nullptr);

	m_pHWFB     = reinterpret_cast<u8 *>(static_cast<uintptr>(pFB->GetBuffer()));
	m_nHWWidth  = pFB->GetWidth();
	m_nHWHeight = pFB->GetHeight();
	m_nHWPitch  = pFB->GetPitch();
	m_nHWDepth  = pFB->GetDepth();

	if (m_nHWWidth >= VM_FB_WIDTH * 2 && m_nHWHeight >= VM_FB_HEIGHT * 2)
	{
		m_nScale = 2;
	}
	else
	{
		m_nScale = 1;
	}

	u32 viewW = VM_FB_WIDTH * m_nScale;
	u32 viewH = VM_FB_HEIGHT * m_nScale;

	m_nOffsetX = (m_nHWWidth > viewW) ? ((m_nHWWidth - viewW) / 2U) : 0U;
	// Align X offset to 4 pixels so destination byte offset is always 8-byte aligned (safe for Device-nGnRE u64 stores)
	m_nOffsetX &= ~3U;
	m_nOffsetY = (m_nHWHeight > viewH) ? ((m_nHWHeight - viewH) / 2U) : 0U;

	// Clear entire hardware framebuffer to black using 64-bit aligned writes
	for (u32 y = 0; y < m_nHWHeight; y++)
	{
		volatile uint64_t *row64 = reinterpret_cast<volatile uint64_t *>(m_pHWFB + y * m_nHWPitch);
		size_t qwords = m_nHWPitch / 8U;
		for (size_t i = 0; i < qwords; i++)
		{
			row64[i] = 0ULL;
		}
	}
}

void CKernel::RenderFrameBuffer(const uint32_t *vm_fb, boolean bForceFull)
{
	if (m_pHWFB == nullptr)
	{
		return;
	}

	const u32 scale = m_nScale;
	const u32 bytesPerPixel = m_nHWDepth / 8U;
	const size_t dstRowBytes = static_cast<size_t>(VM_FB_WIDTH) * scale * bytesPerPixel;
	const size_t dstRowQwords = dstRowBytes / 8U;
	const size_t byteOffsetX = static_cast<size_t>(m_nOffsetX) * bytesPerPixel;

	for (u32 y = 0; y < VM_FB_HEIGHT; y++)
	{
		const uint32_t *srcRow = vm_fb + y * VM_FB_WIDTH;

		if (!bForceFull && m_pShadowFB != nullptr)
		{
			uint32_t *shadowRow = m_pShadowFB + y * VM_FB_WIDTH;
			if (memcmp(shadowRow, srcRow, VM_FB_WIDTH * sizeof(uint32_t)) == 0)
			{
				continue;
			}
			memcpy(shadowRow, srcRow, VM_FB_WIDTH * sizeof(uint32_t));
		}
		else if (m_pShadowFB != nullptr)
		{
			memcpy(m_pShadowFB + y * VM_FB_WIDTH, srcRow, VM_FB_WIDTH * sizeof(uint32_t));
		}

		if (m_nHWDepth == 16)
		{
			if (scale == 2)
			{
				uint32_t *line32 = reinterpret_cast<uint32_t *>(m_LineBuf64);
				for (u32 x = 0; x < VM_FB_WIDTH; x++)
				{
					uint32_t px = srcRow[x];
					uint32_t rgb565 = ((px >> 8) & 0xF800U)
							| ((px >> 5) & 0x07E0U)
							| ((px >> 3) & 0x001FU);
					line32[x] = rgb565 | (rgb565 << 16);
				}

				u8 *dst0 = m_pHWFB + (m_nOffsetY + y * 2U) * m_nHWPitch + byteOffsetX;
				u8 *dst1 = dst0 + m_nHWPitch;
				CopyAligned64ToDevice(dst0, m_LineBuf64, dstRowQwords);
				CopyAligned64ToDevice(dst1, m_LineBuf64, dstRowQwords);
			}
			else
			{
				uint16_t *line16 = reinterpret_cast<uint16_t *>(m_LineBuf64);
				u32 maxW = (VM_FB_WIDTH <= m_nHWWidth) ? VM_FB_WIDTH : m_nHWWidth;
				for (u32 x = 0; x < maxW; x++)
				{
					uint32_t px = srcRow[x];
					line16[x] = static_cast<uint16_t>(
						  ((px >> 8) & 0xF800U)
						| ((px >> 5) & 0x07E0U)
						| ((px >> 3) & 0x001FU));
				}
				if (m_nOffsetY + y < m_nHWHeight)
				{
					u8 *dst0 = m_pHWFB + (m_nOffsetY + y) * m_nHWPitch + byteOffsetX;
					CopyAligned64ToDevice(dst0, m_LineBuf64, (maxW * 2U) / 8U);
				}
			}
		}
		else if (m_nHWDepth == 32)
		{
			if (scale == 2)
			{
				uint64_t *line64 = m_LineBuf64;
				for (u32 x = 0; x < VM_FB_WIDTH; x++)
				{
					uint64_t px = static_cast<uint64_t>(srcRow[x] | 0xFF000000U);
					line64[x] = px | (px << 32);
				}

				u8 *dst0 = m_pHWFB + (m_nOffsetY + y * 2U) * m_nHWPitch + byteOffsetX;
				u8 *dst1 = dst0 + m_nHWPitch;
				CopyAligned64ToDevice(dst0, m_LineBuf64, dstRowQwords);
				CopyAligned64ToDevice(dst1, m_LineBuf64, dstRowQwords);
			}
			else
			{
				uint32_t *line32 = reinterpret_cast<uint32_t *>(m_LineBuf64);
				u32 maxW = (VM_FB_WIDTH <= m_nHWWidth) ? VM_FB_WIDTH : m_nHWWidth;
				for (u32 x = 0; x < maxW; x++)
				{
					line32[x] = srcRow[x] | 0xFF000000U;
				}
				if (m_nOffsetY + y < m_nHWHeight)
				{
					u8 *dst0 = m_pHWFB + (m_nOffsetY + y) * m_nHWPitch + byteOffsetX;
					CopyAligned64ToDevice(dst0, m_LineBuf64, (maxW * 4U) / 8U);
				}
			}
		}
	}
}

void CKernel::PushScancode(int scancode)
{
	if (scancode == 0)
	{
		return;
	}
	unsigned next = (m_nScancodeHead + 1U) & (SCANCODE_QUEUE_SIZE - 1U);
	if (next != m_nScancodeTail)
	{
		m_ScancodeQueue[m_nScancodeHead] = scancode;
		m_nScancodeHead = next;
	}
}

int CKernel::PopScancode(void)
{
	if (m_nScancodeTail == m_nScancodeHead)
	{
		return 0;
	}
	int val = m_ScancodeQueue[m_nScancodeTail];
	m_nScancodeTail = (m_nScancodeTail + 1U) & (SCANCODE_QUEUE_SIZE - 1U);
	return val;
}

void CKernel::KeyStatusHandlerRaw(unsigned char ucModifiers, const unsigned char RawKeys[6])
{
	CKernel *self = s_pThis;
	if (self == nullptr)
	{
		return;
	}

	// Modifier bits 0..7 correspond directly to USB HID usage codes 224..231
	u8 diffMod = self->m_PrevModifiers ^ ucModifiers;
	for (unsigned bit = 0; bit < 8; bit++)
	{
		if (diffMod & (1U << bit))
		{
			int code = 224 + static_cast<int>(bit);
			self->PushScancode((ucModifiers & (1U << bit)) ? code : -code);
		}
	}
	self->m_PrevModifiers = ucModifiers;

	// Key releases: keys in PrevRawKeys that are no longer in RawKeys
	for (unsigned i = 0; i < 6; i++)
	{
		u8 prev = self->m_PrevRawKeys[i];
		if (prev < 4)
		{
			continue;
		}
		boolean stillDown = FALSE;
		for (unsigned j = 0; j < 6; j++)
		{
			if (RawKeys[j] == prev)
			{
				stillDown = TRUE;
				break;
			}
		}
		if (!stillDown)
		{
			self->PushScancode(-static_cast<int>(prev));
		}
	}

	// Key presses: keys in RawKeys that were not in PrevRawKeys
	for (unsigned i = 0; i < 6; i++)
	{
		u8 cur = RawKeys[i];
		if (cur < 4)
		{
			continue;
		}
		boolean wasDown = FALSE;
		for (unsigned j = 0; j < 6; j++)
		{
			if (self->m_PrevRawKeys[j] == cur)
			{
				wasDown = TRUE;
				break;
			}
		}
		if (!wasDown)
		{
			self->PushScancode(static_cast<int>(cur));
		}
	}

	memcpy(self->m_PrevRawKeys, RawKeys, 6);
}

void CKernel::KeyboardRemovedHandler(CDevice *pDevice, void *pContext)
{
	if (s_pThis != nullptr)
	{
		s_pThis->m_pKeyboard = nullptr;
		s_pThis->m_PrevModifiers = 0;
		memset(s_pThis->m_PrevRawKeys, 0, 6);
	}
}

// Translate UART ASCII characters (and ANSI arrow escapes) into USB HID scancode press+release
void CKernel::PushAsciiChar(u8 ch)
{
	// Handle ANSI escape sequences (ESC [ A/B/C/D for arrow keys)
	if (m_AnsiEscState == 1)
	{
		if (ch == '[')
		{
			m_AnsiEscState = 2;
			return;
		}
		m_AnsiEscState = 0;
		PushScancode(41);
		PushScancode(-41);
	}
	else if (m_AnsiEscState == 2)
	{
		m_AnsiEscState = 0;
		int arrow = 0;
		switch (ch)
		{
		case 'A': arrow = 82; break; // Up
		case 'B': arrow = 81; break; // Down
		case 'C': arrow = 79; break; // Right
		case 'D': arrow = 80; break; // Left
		default: break;
		}
		if (arrow != 0)
		{
			PushScancode(arrow);
			PushScancode(-arrow);
			return;
		}
	}

	if (ch == 0x1B)
	{
		m_AnsiEscState = 1;
		m_nAnsiEscTickMs = GetTicksMs();
		return;
	}

	int code = 0;
	boolean shift = FALSE;
	boolean ctrl  = FALSE;

	if (ch >= 'a' && ch <= 'z')
	{
		code = 4 + (ch - 'a');
	}
	else if (ch >= 'A' && ch <= 'Z')
	{
		code = 4 + (ch - 'A');
		shift = TRUE;
	}
	else if (ch >= '1' && ch <= '9')
	{
		code = 30 + (ch - '1');
	}
	else if (ch == '0')
	{
		code = 39;
	}
	else if (ch == '\r' || ch == '\n')
	{
		code = 40; // Enter
	}
	else if (ch == 0x08 || ch == 0x7F)
	{
		code = 42; // Backspace
	}
	else if (ch == '\t')
	{
		code = 43; // Tab
	}
	else if (ch == ' ')
	{
		code = 44; // Space
	}
	else if (ch >= 1 && ch <= 26)
	{
		// Ctrl+A .. Ctrl+Z (e.g. Ctrl+C = 0x03, Ctrl+D = 0x04)
		code = 4 + (ch - 1);
		ctrl = TRUE;
	}
	else
	{
		switch (ch)
		{
		case '!':  code = 30; shift = TRUE; break;
		case '@':  code = 31; shift = TRUE; break;
		case '#':  code = 32; shift = TRUE; break;
		case '$':  code = 33; shift = TRUE; break;
		case '%':  code = 34; shift = TRUE; break;
		case '^':  code = 35; shift = TRUE; break;
		case '&':  code = 36; shift = TRUE; break;
		case '*':  code = 37; shift = TRUE; break;
		case '(':  code = 38; shift = TRUE; break;
		case ')':  code = 39; shift = TRUE; break;
		case '-':  code = 45; break;
		case '_':  code = 45; shift = TRUE; break;
		case '=':  code = 46; break;
		case '+':  code = 46; shift = TRUE; break;
		case '[':  code = 47; break;
		case '{':  code = 47; shift = TRUE; break;
		case ']':  code = 48; break;
		case '}':  code = 48; shift = TRUE; break;
		case '\\': code = 49; break;
		case '|':  code = 49; shift = TRUE; break;
		case ';':  code = 51; break;
		case ':':  code = 51; shift = TRUE; break;
		case '\'': code = 52; break;
		case '"':  code = 52; shift = TRUE; break;
		case '`':  code = 53; break;
		case '~':  code = 53; shift = TRUE; break;
		case ',':  code = 54; break;
		case '<':  code = 54; shift = TRUE; break;
		case '.':  code = 55; break;
		case '>':  code = 55; shift = TRUE; break;
		case '/':  code = 56; break;
		case '?':  code = 56; shift = TRUE; break;
		default:   break;
		}
	}

	if (code != 0)
	{
		if (ctrl)  PushScancode(224);  // Left Ctrl down
		if (shift) PushScancode(225);  // Left Shift down
		PushScancode(code);
		PushScancode(-code);
		if (shift) PushScancode(-225); // Left Shift up
		if (ctrl)  PushScancode(-224); // Left Ctrl up
	}
}

void CKernel::DrainSerialInputToScancodes(void)
{
	u8 buf[32];
	int n = m_Serial.Read(buf, sizeof(buf));
	for (int i = 0; i < n; i++)
	{
		PushAsciiChar(buf[i]);
	}

	if (m_AnsiEscState == 1 && (GetTicksMs() - m_nAnsiEscTickMs >= 25U))
	{
		m_AnsiEscState = 0;
		PushScancode(41);
		PushScancode(-41);
	}
}

void CKernel::PollIO(boolean bFullUSBPoll)
{
	DrainSerialInputToScancodes();

	if (bFullUSBPoll)
	{
		boolean bUpdated = m_USBHCI.UpdatePlugAndPlay();
		if ((bUpdated || m_pKeyboard == nullptr) && m_pKeyboard == nullptr)
		{
			m_pKeyboard = static_cast<CUSBKeyboardDevice *>(
				m_DeviceNameService.GetDevice("ukbd1", FALSE));
			if (m_pKeyboard != nullptr)
			{
				m_pKeyboard->RegisterRemovedHandler(KeyboardRemovedHandler);
				m_pKeyboard->RegisterKeyStatusHandlerRaw(KeyStatusHandlerRaw);
			}
		}
	}
}

int CKernel::CbKbPoll(void *ctx)
{
	return static_cast<CKernel *>(ctx)->PopScancode();
}

void CKernel::CbConsolePutc(void *ctx, char ch)
{
	static_cast<CKernel *>(ctx)->m_Serial.Write(&ch, 1);
}

void CKernel::CbUpdateClock(void *ctx, int32_t *clock_slots)
{
	static_cast<CKernel *>(ctx)->UpdateVMClock(clock_slots);
}

uint32_t CKernel::CbGetTicksMs(void *ctx)
{
	return static_cast<CKernel *>(ctx)->GetTicksMs();
}

void CKernel::CbRenderFb(void *ctx, const uint32_t *vm_fb)
{
	static_cast<CKernel *>(ctx)->RenderFrameBuffer(vm_fb, FALSE);
}

void CKernel::CbPollIo(void *ctx, int full_poll)
{
	static_cast<CKernel *>(ctx)->PollIO(full_poll ? TRUE : FALSE);
}
