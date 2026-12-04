//
//  RawData.cpp
//  MSRLWeb
//
//  RawData class implementation
//

#include "HostMap.h"
#include "RaylibTypes.h"
#include "RawData.h"
#include "miniscript.h"
#include "macros.h"
#include <cstdlib>
#include <cstring>

namespace MiniScript {

// MS2 has no exceptions: intrinsics report runtime errors via the VM and return.
// This helper mirrors the old RuntimeException/IndexException(...).raise() sites.
static IntrinsicResult raiseError(Context context, const char* msg) {
	context.vm.RaiseRuntimeError(msg);
	return IntrinsicResult::Null;
}


// Check if this system is little endian
static bool IsSystemLittleEndian() {
    uint16_t test = 0x0001;
    return *((uint8_t*)&test) == 0x01;
}

static const bool kSystemIsLittleEndian = IsSystemLittleEndian();

//--------------------------------------------------------------------------------
// BinaryData implementation
//--------------------------------------------------------------------------------

// A failed allocation may only mean that unreachable RawData buffers are still
// waiting to be swept, since a buffer is not freed until its handle is
// collected.  So collect once and try again before giving up.  One retry only:
// if a full mark-sweep did not free enough, nothing is reclaimable and a second
// pass would just burn time on the way to the same failure.
//
// Both callers below run inside an intrinsic, which VM.MarkRoots covers (it
// scans the current frame's registers), and neither holds a GC Value in a local
// at the point of the call -- the requirement stated on GCManager::MaybeCollect.
static unsigned char* AllocOrCollect(int size) {
    unsigned char* p = (unsigned char*)malloc(size);
    if (p != nullptr) return p;
    GCManager::CollectGarbage();
    return (unsigned char*)malloc(size);
}

static unsigned char* ReallocOrCollect(unsigned char* oldPtr, int size) {
    unsigned char* p = (unsigned char*)realloc(oldPtr, size);
    if (p != nullptr) return p;
    GCManager::CollectGarbage();
    return (unsigned char*)realloc(oldPtr, size);
}

BinaryData* BinaryData::New(int size) {
    unsigned char* bytes = nullptr;
    if (size > 0) {
        bytes = AllocOrCollect(size);
        if (bytes == nullptr) return nullptr;
        memset(bytes, 0, size);
    }
    return new BinaryData(bytes, size, true);
}

BinaryData::BinaryData(unsigned char* buffer, int size, bool own)
    : bytes(buffer), length(size), littleEndian(true), ownsBuffer(own) {
}

BinaryData::~BinaryData() {
    if (ownsBuffer && bytes != nullptr) {
        free(bytes);
        bytes = nullptr;
    }
}

bool BinaryData::Resize(int newSize) {
    if (!ownsBuffer) {
        // Defensive: the resize intrinsic guards this and reports a script-level
        // error via the VM; we simply refuse the resize here.
        return false;
    }

    if (newSize == length) return true;

    if (newSize == 0) {
        if (bytes != nullptr) {
            free(bytes);
            bytes = nullptr;
        }
        length = 0;
        return true;
    }

    unsigned char* newBytes = ReallocOrCollect(bytes, newSize);
    if (newBytes == nullptr) return false;

    // Zero out any new bytes
    if (newSize > length) {
        memset(newBytes + length, 0, newSize - length);
    }

    bytes = newBytes;
    length = newSize;
    return true;
}

void BinaryData::ReleaseOwnership() {
    ownsBuffer = false;
}

void BinaryData::TakeOwnership() {
    ownsBuffer = true;
}

uint16_t BinaryData::SwapUInt16(uint16_t value) const {
    return ((value & 0xFF00) >> 8) | ((value & 0x00FF) << 8);
}

uint32_t BinaryData::SwapUInt32(uint32_t value) const {
    return ((value & 0xFF000000) >> 24) |
           ((value & 0x00FF0000) >> 8) |
           ((value & 0x0000FF00) << 8) |
           ((value & 0x000000FF) << 24);
}

uint64_t BinaryData::SwapUInt64(uint64_t value) const {
    return ((value & 0xFF00000000000000ULL) >> 56) |
           ((value & 0x00FF000000000000ULL) >> 40) |
           ((value & 0x0000FF0000000000ULL) >> 24) |
           ((value & 0x000000FF00000000ULL) >> 8) |
           ((value & 0x00000000FF000000ULL) << 8) |
           ((value & 0x0000000000FF0000ULL) << 24) |
           ((value & 0x000000000000FF00ULL) << 40) |
           ((value & 0x00000000000000FFULL) << 56);
}

uint8_t BinaryData::GetUInt8(int offset) const {
    return bytes[offset];
}

void BinaryData::SetUInt8(int offset, uint8_t value) {
    bytes[offset] = value;
}

int8_t BinaryData::GetInt8(int offset) const {
    return (int8_t)bytes[offset];
}

void BinaryData::SetInt8(int offset, int8_t value) {
    bytes[offset] = (uint8_t)value;
}

uint16_t BinaryData::GetUInt16(int offset) const {
    uint16_t value;
    memcpy(&value, bytes + offset, sizeof(uint16_t));
    if (littleEndian != kSystemIsLittleEndian) {
        value = SwapUInt16(value);
    }
    return value;
}

void BinaryData::SetUInt16(int offset, uint16_t value) {
    if (littleEndian != kSystemIsLittleEndian) {
        value = SwapUInt16(value);
    }
    memcpy(bytes + offset, &value, sizeof(uint16_t));
}

int16_t BinaryData::GetInt16(int offset) const {
    return (int16_t)GetUInt16(offset);
}

void BinaryData::SetInt16(int offset, int16_t value) {
    SetUInt16(offset, (uint16_t)value);
}

uint32_t BinaryData::GetUInt32(int offset) const {
    uint32_t value;
    memcpy(&value, bytes + offset, sizeof(uint32_t));
    if (littleEndian != kSystemIsLittleEndian) {
        value = SwapUInt32(value);
    }
    return value;
}

void BinaryData::SetUInt32(int offset, uint32_t value) {
    if (littleEndian != kSystemIsLittleEndian) {
        value = SwapUInt32(value);
    }
    memcpy(bytes + offset, &value, sizeof(uint32_t));
}

int32_t BinaryData::GetInt32(int offset) const {
    return (int32_t)GetUInt32(offset);
}

void BinaryData::SetInt32(int offset, int32_t value) {
    SetUInt32(offset, (uint32_t)value);
}

float BinaryData::GetFloat(int offset) const {
    uint32_t bits = GetUInt32(offset);
    float value;
    memcpy(&value, &bits, sizeof(float));
    return value;
}

void BinaryData::SetFloat(int offset, float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(float));
    SetUInt32(offset, bits);
}

double BinaryData::GetDouble(int offset) const {
    uint64_t bits;
    memcpy(&bits, bytes + offset, sizeof(uint64_t));
    if (littleEndian != kSystemIsLittleEndian) {
        bits = SwapUInt64(bits);
    }
    double value;
    memcpy(&value, &bits, sizeof(double));
    return value;
}

void BinaryData::SetDouble(int offset, double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(double));
    if (littleEndian != kSystemIsLittleEndian) {
        bits = SwapUInt64(bits);
    }
    memcpy(bytes + offset, &bits, sizeof(uint64_t));
}

String BinaryData::GetUTF8(int offset, int byteCount) const {
    if (byteCount <= 0) return String();

    // Find null terminator if present
    int actualCount = 0;
    for (int i = 0; i < byteCount && offset + i < length; i++) {
        if (bytes[offset + i] == 0) break;
        actualCount++;
    }

    if (actualCount == 0) return String();

    // Create string from UTF-8 bytes
    return String((const char*)(bytes + offset), actualCount);
}

int BinaryData::SetUTF8(int offset, const String& value) {
    if (value.empty()) return 0;

    int bytesToCopy = value.LengthB();
    if (offset + bytesToCopy > length) {
        bytesToCopy = length - offset;
    }

    if (bytesToCopy > 0) {
        memcpy(bytes + offset, value.c_str(), bytesToCopy);
    }

    return bytesToCopy;
}

//--------------------------------------------------------------------------------
// MiniScript RawData class
//--------------------------------------------------------------------------------

static const Value& kHandle() { static Value v("_handle"); return v; }
static const Value& kLittleEndian() { static Value v("littleEndian"); return v; }

// The buffer behind a RawData lives in a GCHandle, so it is released when the
// last map referring to it becomes unreachable -- no explicit dispose, and no
// leak when a script simply drops the value.  Before this, "_handle" held the
// pointer as a number and nothing ever freed it.
//
// The finalizer only deletes the wrapper.  Whether the *buffer* is freed is
// BinaryData's own decision: its destructor checks ownsBuffer, so a borrowed
// buffer (one raylib will free itself, see UnloadWaveSamples / UnloadFileData)
// is left alone.  That keeps the existing ownership API working unchanged.
static void BinaryDataFinalizer(void* p) {
    delete (BinaryData*)p;
}

static Value MakeHandle(BinaryData* data) {
    return Value::NewHandle(data, BinaryDataFinalizer);
}

// The BinaryData behind a handle Value, or null if it is not one.  Check the
// finalizer, so that some other kind of handle (such as a Matrix's) is never
// mistaken for a RawData buffer.
static BinaryData* HandleData(Value handleVal) {
    if (!handleVal.IsHandle()) return nullptr;
    if (GCManager::GetHandle(handleVal).Callback != BinaryDataFinalizer) return nullptr;
    return (BinaryData*)handleVal.HandlePtr();
}

// Helper: get BinaryData from a RawData object
static BinaryData* GetBinaryData(Context context) {
    Value self = context.GetVar(String("self"));
    if (self.Type() != ValueType::Map) {
        { context.vm.RaiseRuntimeError("RawData required for self parameter"); return nullptr; }
    }

    ValueDict map = self.GetDict();
    Value handleVal = map.Lookup(kHandle(), Value::Null);

    BinaryData* data = HandleData(handleVal);
    if (data == nullptr) return nullptr;

    // Update littleEndian from the map
    Value leVal = map.Lookup(kLittleEndian(), Value::one);
    if (data != nullptr) {
        data->littleEndian = leVal.BoolValue();
    }

    return data;
}

// Return true if `v` is a RawData object: a map with the RawData class in its
// __isa chain.  (Used to tell a bare `new RawData`, which has no buffer yet,
// from some other map that merely lacks a _handle.)
static bool IsRawData(Value v) {
    Value rawDataClass = RawDataClass();
    Value cur = v;
    for (int depth = 0; depth < 256; depth++) {
        if (cur.Type() != ValueType::Map) return false;
        Value next = cur.GetDict().Lookup(Value::magicIsA, Value::Null);
        if (next.IsNull()) return false;
        if (next.RefEquals(rawDataClass)) return true;
        cur = next;
    }
    return false;
}

// Resize this RawData's buffer, allocating it if it had none and releasing it
// if the new size is zero.  Shared by rd.resize and the rd.len setter.
static IntrinsicResult ResizeRawData(Context context, int newSize) {
    if (newSize < 0) {
        return raiseError(context, "size must be >= 0");
    }

    Value self = context.GetArg(0);
    ValueDict map = self.GetDict();
    BinaryData* oldData = GetBinaryData(context);

    if (oldData != nullptr && oldData->length == newSize) {
        return IntrinsicResult::Null;
    }

    if (newSize == 0) {
        // Dropping the handle is the release: the finalizer deletes the
        // BinaryData once nothing else refers to it.  Deleting it here
        // instead would leave the handle dangling and double-free on sweep.
        map.SetValue(kHandle(), Value::Null);
        return IntrinsicResult::Null;
    }

    // Create new data or resize existing
    if (oldData == nullptr) {
        BinaryData* newData = BinaryData::New(newSize);
        if (newData == nullptr) return raiseError(context, "out of memory");
        map.SetValue(kHandle(), MakeHandle(newData));
    } else {
        if (!oldData->ownsBuffer) return raiseError(context, "Cannot resize RawData buffer that we don't own");
        if (!oldData->Resize(newSize)) return raiseError(context, "out of memory");
    }

    return IntrinsicResult::Null;
}

static Value BuildRawDataClass() {
    ValueDict rawDataClass;

    rawDataClass.SetValue(kHandle(), Value::Null);
    rawDataClass.SetValue(kLittleEndian(), Value::one);

    Intrinsic f;

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.set_Code(INTRINSIC_LAMBDA {
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return IntrinsicResult::Zero;
        return IntrinsicResult(Value(data->length));
    });
    // get the size of this RawData object in bytes
    rawDataClass.SetValue("len", WithNote(f,
    	"get the size of this RawData object in bytes"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("bytes", 32);
    f.set_Code(INTRINSIC_LAMBDA {
        return ResizeRawData(context, context.GetArg(1).IntValue());
    });
    // resize this RawData object to the given number of bytes
    rawDataClass.SetValue("resize", WithNote(f,
    	"resize this RawData object to the given number of bytes (default 32); "
    	"new bytes are zero"));

    // rd.len = n
    //
    // The same operation as rd.resize, spelled as an assignment.  resize stays:
    // this class is Mini Micro's, and there is public code that calls it.

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("value");
    f.set_Code(INTRINSIC_LAMBDA {
        Value v = context.GetArg(1);
        if (v.Type() != ValueType::Number) return raiseError(context, "number required");
        return ResizeRawData(context, v.IntValue());
    });
    // set the size of this RawData object in bytes (same as resize)
    rawDataClass.SetValue("len=", WithNote(f,
    	"set the size of this RawData object in bytes (same as resize)"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset >= data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetUInt8(offset));
    });
    // get unsigned byte (0-255) at the given byte offset
    rawDataClass.SetValue("byte", WithNote(f,
    	"get unsigned byte (0-255) at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        int value = context.GetArg(2).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset >= data->length) return raiseError(context, "index out of range");

        data->SetUInt8(offset, (uint8_t)value);
        return IntrinsicResult::Null;
    });
    // set unsigned byte at the given byte offset
    rawDataClass.SetValue("setByte", WithNote(f,
    	"set unsigned byte at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset >= data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetInt8(offset));
    });
    // get signed byte (-128 to 127) at the given byte offset
    rawDataClass.SetValue("sbyte", WithNote(f,
    	"get signed byte (-128 to 127) at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        int value = context.GetArg(2).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset >= data->length) return raiseError(context, "index out of range");

        data->SetInt8(offset, (int8_t)value);
        return IntrinsicResult::Null;
    });
    // set signed byte at the given byte offset
    rawDataClass.SetValue("setSbyte", WithNote(f,
    	"set signed byte at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 2 > data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetUInt16(offset));
    });
    // get unsigned 16-bit integer (0-65535) at the given byte offset
    rawDataClass.SetValue("ushort", WithNote(f,
    	"get unsigned 16-bit integer (0-65535) at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        int value = context.GetArg(2).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 2 > data->length) return raiseError(context, "index out of range");

        data->SetUInt16(offset, (uint16_t)value);
        return IntrinsicResult::Null;
    });
    // set unsigned 16-bit integer at the given byte offset
    rawDataClass.SetValue("setUshort", WithNote(f,
    	"set unsigned 16-bit integer at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 2 > data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetInt16(offset));
    });
    // get signed 16-bit integer (-32768 to 32767) at the given byte offset
    rawDataClass.SetValue("short", WithNote(f,
    	"get signed 16-bit integer (-32768 to 32767) at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        int value = context.GetArg(2).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 2 > data->length) return raiseError(context, "index out of range");

        data->SetInt16(offset, (int16_t)value);
        return IntrinsicResult::Null;
    });
    // set signed 16-bit integer at the given byte offset
    rawDataClass.SetValue("setShort", WithNote(f,
    	"set signed 16-bit integer at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 4 > data->length) return raiseError(context, "index out of range");

        return IntrinsicResult((double)data->GetUInt32(offset));
    });
    // get unsigned 32-bit integer at the given byte offset
    rawDataClass.SetValue("uint", WithNote(f,
    	"get unsigned 32-bit integer (0-4294967295) at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        double value = context.GetArg(2).DoubleValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 4 > data->length) return raiseError(context, "index out of range");

        data->SetUInt32(offset, (uint32_t)value);
        return IntrinsicResult::Null;
    });
    // set unsigned 32-bit integer at the given byte offset
    rawDataClass.SetValue("setUint", WithNote(f,
    	"set unsigned 32-bit integer at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 4 > data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetInt32(offset));
    });
    // get signed 32-bit integer at the given byte offset
    rawDataClass.SetValue("int", WithNote(f,
    	"get signed 32-bit integer at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        int value = context.GetArg(2).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 4 > data->length) return raiseError(context, "index out of range");

        data->SetInt32(offset, value);
        return IntrinsicResult::Null;
    });
    // set signed 32-bit integer at the given byte offset
    rawDataClass.SetValue("setInt", WithNote(f,
    	"set signed 32-bit integer at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 4 > data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetFloat(offset));
    });
    // get 32-bit float at the given byte offset
    rawDataClass.SetValue("float", WithNote(f,
    	"get 32-bit float at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        float value = context.GetArg(2).FloatValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 4 > data->length) return raiseError(context, "index out of range");

        data->SetFloat(offset, value);
        return IntrinsicResult::Null;
    });
    // set 32-bit float at the given byte offset
    rawDataClass.SetValue("setFloat", WithNote(f,
    	"set 32-bit float at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 8 > data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetDouble(offset));
    });
    // get 64-bit double at the given byte offset
    rawDataClass.SetValue("double", WithNote(f,
    	"get 64-bit double at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", 0);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        double value = context.GetArg(2).DoubleValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset + 8 > data->length) return raiseError(context, "index out of range");

        data->SetDouble(offset, value);
        return IntrinsicResult::Null;
    });
    // set 64-bit double at the given byte offset
    rawDataClass.SetValue("setDouble", WithNote(f,
    	"set 64-bit double at the given byte offset"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("bytes", -1);
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        int byteCount = context.GetArg(2).IntValue();
        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (byteCount < 0) byteCount = data->length - offset;
        if (offset < 0 || byteCount < 0) return raiseError(context, "index out of range");

        return IntrinsicResult(data->GetUTF8(offset, byteCount));
    });
    // get UTF-8 string from the given byte offset (bytes=-1 reads to end)
    rawDataClass.SetValue("utf8", WithNote(f,
    	"get UTF-8 string from the given byte offset (bytes=-1 reads to end); "
    	"stops early at a zero byte"));

    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("offset", 0);
    f.AddParam("value", "");
    f.set_Code(INTRINSIC_LAMBDA {
        int offset = context.GetArg(1).IntValue();
        String value = context.GetArg(2).ToString();
        if (value.empty()) return IntrinsicResult::Zero;

        BinaryData* data = GetBinaryData(context);
        if (data == nullptr) return raiseError(context, "index out of range");

        if (offset < 0) offset += data->length;
        if (offset < 0 || offset >= data->length) return raiseError(context, "index out of range");

        return IntrinsicResult(data->SetUTF8(offset, value));
    });
    // write a UTF-8 string at the given byte offset; returns bytes written
    rawDataClass.SetValue("setUtf8", WithNote(f,
    	"write a UTF-8 string at the given byte offset, truncated to fit; "
    	"returns bytes written"));

    // copyFrom(src, srcOffset, destOffset, bytes) -- copy bytes from another
    // RawData (or this one) into this one.  bytes = -1 means as many as
    // there are; a larger count than there is room for is clamped.  The two
    // ranges may be in the same buffer and overlap in any way: memmove copies
    // as if the source bytes were first copied somewhere else.
    f = Intrinsic::Create("");
    f.AddParam("self");
    f.AddParam("src");
    f.AddParam("srcOffset", 0);
    f.AddParam("destOffset", 0);
    f.AddParam("bytes", -1);
    f.set_Code(INTRINSIC_LAMBDA {
        // A RawData with no buffer yet (a bare `new RawData`) has no _handle;
        // like `len`, treat it as holding 0 bytes, on either side of the copy.
        Value self = context.GetArg(0);
        if (self.Type() != ValueType::Map) return IntrinsicResult(ErrorTypes::TypeError("RawData", self));
        Value hv = self.GetDict().Lookup(kHandle(), Value::Null);
        BinaryData* data = HandleData(hv);
        int destLen = -1;
        if (data != nullptr) destLen = data->length;
        else if (hv.IsNull()) destLen = 0;
        if (destLen < 0) return IntrinsicResult(ErrorTypes::FileError("RawData has no buffer"));
        Value src = context.GetArg(1);
        BinaryData* srcData = nullptr;
        int srcLen = -1;
        if (src.Type() == ValueType::Map) {
            Value srcHv = src.GetDict().Lookup(kHandle(), Value::Null);
            srcData = HandleData(srcHv);
            if (srcData != nullptr) srcLen = srcData->length;
            else if (srcHv.IsNull() && IsRawData(src)) srcLen = 0;
        }
        if (srcLen < 0) return IntrinsicResult(ErrorTypes::TypeError("RawData", src));
        int srcOff = context.GetArg(2).IntValue();
        if (srcOff < 0) srcOff += srcLen;
        if (srcOff < 0 || srcOff > srcLen) return IntrinsicResult(ErrorTypes::FileError("srcOffset out of bounds"));
        int destOff = context.GetArg(3).IntValue();
        if (destOff < 0) destOff += destLen;
        if (destOff < 0 || destOff > destLen) return IntrinsicResult(ErrorTypes::FileError("destOffset out of bounds"));
        int count = context.GetArg(4).IntValue();
        if (count < -1) return IntrinsicResult(ErrorTypes::FileError("invalid byte count"));
        if (count < 0 || count > srcLen - srcOff) count = srcLen - srcOff;
        if (count > destLen - destOff) count = destLen - destOff;
        if (count > 0 && srcData && srcData->bytes && data && data->bytes) {
            memmove(data->bytes + destOff, srcData->bytes + srcOff, count);
        }
        return IntrinsicResult(Value((double)count));
    });
    rawDataClass.SetValue("copyFrom", WithNote(f,
    	"copy bytes from another RawData (src) into this one, returning the "
    	"number of bytes copied.  With bytes=-1, copy to the end of src, or as "
    	"many as fit"));

    return GCManager::NewMapFromDict(rawDataClass);
}

// Each program's own copy (see HostMap.h).  Not frozen at the latch: scripts
// extend it (matrixUtil adds methods to Matrix), and a program's copy is its
// own business.  The display name is what makes str(x) report
// {"__isa": RawData, ...} rather than dumping every method in the class.
Value RawDataClass() {
    static HostMap hostMap("RawData", BuildRawDataClass, nullptr, /*freezeAtLatch*/ false);
    return hostMap.Get();
}

Value RawDataToValue(BinaryData* data) {
    if (data == nullptr) return Value::Null;

	ValueDict instance;
	instance.SetValue(Value::magicIsA, RawDataClass());
    instance.SetValue(kHandle(), MakeHandle(data));
	instance.SetValue(kLittleEndian(), Value(data->littleEndian ? 1.0 : 0.0));
    return DynamicMap(instance);
}

BinaryData* ValueToRawData(Value value) {
    if (value.Type() != ValueType::Map) return nullptr;

    ValueDict map = value.GetDict();
    Value handleVal = map.Lookup(kHandle(), Value::Null);

    BinaryData* data = HandleData(handleVal);
    if (data == nullptr) return nullptr;

    // Update littleEndian setting
    if (data != nullptr) {
        Value leVal = map.Lookup(kLittleEndian(), Value::one);
        data->littleEndian = leVal.BoolValue();
    }

    return data;
}

BinaryData* RawDataEnsureSize(Value value, int size, String* outErr) {
    if (value.Type() != ValueType::Map) {
        *outErr = "RawData required";
        return nullptr;
    }
    ValueDict map = value.GetDict();
    BinaryData* data = HandleData(map.Lookup(kHandle(), Value::Null));

    if (data == nullptr) {
        // A bare `new RawData` has no buffer at all.  Make one the same way the
        // resize intrinsic does, handle and all, so the two paths cannot drift.
        data = BinaryData::New(size);
        if (data == nullptr) {
            *outErr = "out of memory";
            return nullptr;
        }
        map.SetValue(kHandle(), MakeHandle(data));
    } else if (data->length < size) {
        if (!data->ownsBuffer) {
            *outErr = "cannot grow a RawData buffer that we don't own";
            return nullptr;
        }
        if (!data->Resize(size)) {
            *outErr = "out of memory";
            return nullptr;
        }
    }

    data->littleEndian = map.Lookup(kLittleEndian(), Value::one).BoolValue();
    return data;
}

} // namespace MiniScript
