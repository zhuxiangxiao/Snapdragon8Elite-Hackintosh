// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef _IOKIT_HID_IOHIDEVENT_H
#define _IOKIT_HID_IOHIDEVENT_H

#include <IOKit/IOTypes.h>
#include <libkern/c++/OSObject.h>

typedef uint32_t IOHIDEventType;
typedef uint32_t IOHIDBiometricEventType;

enum {
    kIOHIDEventTypeAmbientLightSensor = 12,
};

class IOHIDEvent : public OSObject {
    OSDeclareDefaultStructors(IOHIDEvent)
public:
    static IOHIDEvent *ambientLightSensorEvent(
        AbsoluteTime timeStamp,
        UInt32 level,
        UInt32 ch0 = 0,
        UInt32 ch1 = 0,
        UInt32 ch2 = 0,
        UInt32 ch3 = 0,
        IOOptionBits options = 0);
};

#endif /* _IOKIT_HID_IOHIDEVENT_H */
