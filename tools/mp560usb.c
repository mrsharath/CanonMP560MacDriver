/*
 * mp560usb - talk to the MP560's USB printer interface directly (for
 * protocol exploration). Reads the IEEE 1284 device ID, optionally sends
 * a file to the bulk-out pipe and prints whatever comes back on bulk-in.
 *
 *   mp560usb                 print the device ID
 *   mp560usb send FILE       send FILE, then read replies for ~3 s
 *
 * Only use while no print job is running.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VID 0x04a9
#define PID 0x173e

static IOUSBInterfaceInterface300 **find_printer_if(UInt8 *ifnum)
{
  CFMutableDictionaryRef m = IOServiceMatching(kIOUSBDeviceClassName);
  int v = VID, p = PID;
  CFDictionarySetValue(m, CFSTR(kUSBVendorID), CFNumberCreate(NULL, kCFNumberIntType, &v));
  CFDictionarySetValue(m, CFSTR(kUSBProductID), CFNumberCreate(NULL, kCFNumberIntType, &p));
  io_service_t dev = IOServiceGetMatchingService(kIOMainPortDefault, m);
  if (!dev) { fprintf(stderr, "MP560 not found on USB\n"); return NULL; }

  IOCFPlugInInterface **plug; SInt32 score;
  if (IOCreatePlugInInterfaceForService(dev, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score)) {
    fprintf(stderr, "cannot open device\n"); return NULL;
  }
  IOUSBDeviceInterface **d;
  (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID), (LPVOID *)&d);
  (*plug)->Release(plug);

  IOUSBFindInterfaceRequest req = { 7, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
  io_iterator_t it;
  (*d)->CreateInterfaceIterator(d, &req, &it);
  io_service_t ifs = IOIteratorNext(it);
  if (!ifs) { fprintf(stderr, "no printer interface\n"); return NULL; }
  if (IOCreatePlugInInterfaceForService(ifs, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score)) {
    fprintf(stderr, "cannot open interface\n"); return NULL;
  }
  IOUSBInterfaceInterface300 **intf;
  (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&intf);
  (*plug)->Release(plug);
  (*intf)->GetInterfaceNumber(intf, ifnum);
  return intf;
}

static void device_id(IOUSBInterfaceInterface300 **intf, UInt8 ifnum)
{
  unsigned char buf[1024];
  IOUSBDevRequest r;
  r.bmRequestType = USBmakebmRequestType(kUSBIn, kUSBClass, kUSBInterface);
  r.bRequest = 0;
  r.wValue = 0;
  r.wIndex = (UInt16)(ifnum << 8);
  r.wLength = sizeof buf;
  r.pData = buf;
  if ((*intf)->ControlRequest(intf, 0, &r) == kIOReturnSuccess && r.wLenDone > 2) {
    int n = (buf[0] << 8) | buf[1];
    if (n > (int)r.wLenDone) n = (int)r.wLenDone;
    printf("DEVICE ID: %.*s\n", n - 2, buf + 2);
  } else {
    printf("DEVICE ID: (request failed)\n");
  }
}

int main(int argc, char **argv)
{
  UInt8 ifnum = 0;
  IOUSBInterfaceInterface300 **intf = find_printer_if(&ifnum);
  if (!intf) return 1;
  IOReturn kr = (*intf)->USBInterfaceOpen(intf);
  if (kr) { fprintf(stderr, "USBInterfaceOpen failed 0x%x (printer busy?)\n", kr); return 1; }

  UInt8 npipes, in = 0, out = 0;
  (*intf)->GetNumEndpoints(intf, &npipes);
  for (UInt8 i = 1; i <= npipes; i++) {
    UInt8 dir, num, tt, interval; UInt16 mps;
    (*intf)->GetPipeProperties(intf, i, &dir, &num, &tt, &mps, &interval);
    if (tt == kUSBBulk && dir == kUSBIn) in = i;
    if (tt == kUSBBulk && dir == kUSBOut) out = i;
  }

  device_id(intf, ifnum);

  if (argc >= 3 && !strcmp(argv[1], "send")) {
    FILE *f = fopen(argv[2], "rb");
    if (!f) { perror(argv[2]); return 1; }
    static unsigned char data[65536];
    size_t n = fread(data, 1, sizeof data, f);
    fclose(f);
    kr = (*intf)->WritePipeTO(intf, out, data, (UInt32)n, 3000, 3000);
    fprintf(stderr, "wrote %zu bytes (0x%x)\n", n, kr);
    for (int tries = 0; tries < 6; tries++) {
      unsigned char rb[8192];
      UInt32 len = sizeof rb - 1;
      kr = (*intf)->ReadPipeTO(intf, in, rb, &len, 500, 500);
      if (kr == kIOReturnSuccess && len) {
        rb[len] = 0;
        printf("READ %u bytes:\n", (unsigned)len);
        fwrite(rb, 1, len, stdout);
        printf("\n");
      } else if (kr) {
        (*intf)->ClearPipeStallBothEnds(intf, in);
      }
    }
    device_id(intf, ifnum);
  }
  (*intf)->USBInterfaceClose(intf);
  (*intf)->Release(intf);
  return 0;
}
