//
// kernel.h - Circle Bare-Metal Kernel Hosting the Eternal Subleq+ VM on RPi 5
//
#ifndef _eternal_rpi5_kernel_h
#define _eternal_rpi5_kernel_h

#include <circle/actled.h>
#include <circle/koptions.h>
#include <circle/devicenameservice.h>
#include <circle/screen.h>
#include <circle/serial.h>
#include <circle/exceptionhandler.h>
#include <circle/interrupt.h>
#include <circle/timer.h>
#include <circle/logger.h>
#include <circle/cputhrottle.h>
#include <circle/usb/usbhcidevice.h>
#include <circle/usb/usbkeyboard.h>
#include <circle/types.h>
#include <SDCard/emmc.h>
#include <fatfs/ff.h>

#include "vm.h"

enum TShutdownMode
{
	ShutdownNone,
	ShutdownHalt,
	ShutdownReboot
};

class CKernel
{
public:
	CKernel(void);
	~CKernel(void);

	boolean Initialize(void);
	TShutdownMode Run(void);

private:
	// Capsule loading & first-time UART provisioning
	boolean LoadCapsule(int32_t *mem);
	boolean LoadRawCapsuleFromSD(const char *path, int32_t *mem);
	boolean LoadXzCapsuleFromSD(const char *path, int32_t *mem);
	boolean DecompressXzBufferToMem(const u8 *xzBuf, size_t xzSize, int32_t *mem);
	boolean ReceiveXzCapsuleOverUART(int32_t *mem);
	boolean SaveBufferToSD(const char *path, const u8 *buf, size_t size);

	// Display setup & fast dirty-row native HDMI renderer
	void PrepareDisplayViewport(void);
	void RenderFrameBuffer(const uint32_t *vm_fb, boolean bForceFull = FALSE);

	// Hardware counter timekeeping
	void InitClock(void);
	void UpdateVMClock(int32_t *clock_slots) const;
	uint32_t GetTicksMs(void) const;

	// Keyboard (USB HID raw scancodes + UART ASCII -> HID scancode injection)
	void PollIO(boolean bFullUSBPoll);
	void DrainSerialInputToScancodes(void);
	void PushScancode(int scancode);
	int PopScancode(void);
	void PushAsciiChar(u8 ch);

	static void KeyStatusHandlerRaw(unsigned char ucModifiers, const unsigned char RawKeys[6]);
	static void KeyboardRemovedHandler(CDevice *pDevice, void *pContext);

	// Static VM callback trampolines
	static int CbKbPoll(void *ctx);
	static void CbConsolePutc(void *ctx, char ch);
	static void CbUpdateClock(void *ctx, int32_t *clock_slots);
	static uint32_t CbGetTicksMs(void *ctx);
	static void CbRenderFb(void *ctx, const uint32_t *vm_fb);
	static void CbPollIo(void *ctx, int full_poll);

private:
	CActLED            m_ActLED;
	CKernelOptions     m_Options;
	CDeviceNameService m_DeviceNameService;
	CScreenDevice      m_Screen;
	CSerialDevice      m_Serial;
	CExceptionHandler  m_ExceptionHandler;
	CInterruptSystem   m_Interrupt;
	CTimer             m_Timer;
	CLogger            m_Logger;
	CCPUThrottle       m_CPUThrottle;
	CUSBHCIDevice      m_USBHCI;
	CEMMCDevice        m_EMMC;
	FATFS              m_FileSystem;
	boolean            m_bMounted;

	// Native HDMI framebuffer geometry
	u8                *m_pHWFB;
	u32                m_nHWWidth;
	u32                m_nHWHeight;
	u32                m_nHWPitch;
	u32                m_nHWDepth;
	u32                m_nScale;
	u32                m_nOffsetX;
	u32                m_nOffsetY;
	uint32_t          *m_pShadowFB;
	alignas(16) uint64_t m_LineBuf64[(VM_FB_WIDTH * 2 * 4) / 8];

	// ARMv8 physical counter state
	u64                m_nCntFrq;
	u64                m_nBootCntPct;
	u64                m_nBaseEpochSec;

	// Keyboard state & scancode FIFO
	CUSBKeyboardDevice *m_pKeyboard;
	u8                 m_PrevModifiers;
	u8                 m_PrevRawKeys[6];
	u8                 m_AnsiEscState;
	uint32_t           m_nAnsiEscTickMs;

	static constexpr unsigned SCANCODE_QUEUE_SIZE = 1024;
	int                m_ScancodeQueue[SCANCODE_QUEUE_SIZE];
	volatile unsigned  m_nScancodeHead;
	volatile unsigned  m_nScancodeTail;

	static CKernel    *s_pThis;
};

#endif
