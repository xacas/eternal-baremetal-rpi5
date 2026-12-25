//
// usbfactory.cpp - Minimal USB Device Factory (Hub + HID Keyboard only)
//
// Overrides Circle's default CUSBDeviceFactory::GetDevice so that only USB hubs
// and USB HID boot keyboards are bound. Avoids binding USB Audio/MIDI drivers
// to composite USB test-bench controllers (e.g. Pico 2 HID+MIDI bridges).
//
#include <circle/usb/usbdevicefactory.h>
#include <circle/usb/usbstandardhub.h>
#include <circle/usb/usbkeyboard.h>
#include <circle/koptions.h>
#include <circle/logger.h>
#include <assert.h>

CUSBFunction *CUSBDeviceFactory::GetDevice(CUSBFunction *pParent, CString *pName)
{
	assert(pParent != nullptr);
	assert(pName != nullptr);

	const char *pUSBIgnore = CKernelOptions::Get()->GetUSBIgnore();
	if (pUSBIgnore != nullptr && pName->Compare(pUSBIgnore) == 0)
	{
		delete pName;
		return nullptr;
	}

	CUSBFunction *pResult = nullptr;

	if (pName->Compare("int9-0-0") == 0 || pName->Compare("int9-0-2") == 0)
	{
		pResult = new CUSBStandardHub(pParent);
	}
	else if (pName->Compare("int3-1-1") == 0)
	{
		pResult = new CUSBKeyboardDevice(pParent);
	}

	if (pResult != nullptr)
	{
		pResult->GetDevice()->LogWrite(LogNotice, "Using device/interface %s", (const char *)*pName);
	}

	delete pName;
	return pResult;
}
