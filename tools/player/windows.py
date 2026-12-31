"""Windows Bluetooth SPP transport for a single paired HM901R. No inquiry."""
import struct
import sys

SPP = bytes.fromhex("0111000000000010800000805f9b34fb")


def endpoint(address):
    if not 0 < address < 0xffffffffffff:
        raise ValueError("Invalid Bluetooth address")
    return struct.pack("<HQ16sI", 32, address, SPP, 0)


def paired():
    import ctypes as c

    class Search(c.Structure):
        _fields_ = [(name, c.c_uint32) for name in
                    ("size", "paired", "remembered", "unknown", "connected", "inquiry")]
        _fields_ += [("interval", c.c_ubyte), ("radio", c.c_void_p)]

    class Device(c.Structure):
        _fields_ = [("size", c.c_uint32), ("address", c.c_uint64), ("cod", c.c_uint32),
                    ("connected", c.c_uint32), ("remembered", c.c_uint32), ("paired", c.c_uint32),
                    ("times", c.c_uint16 * 16), ("name", c.c_wchar * 248)]

    bt = c.WinDLL("bthprops.cpl", use_last_error=True)
    bt.BluetoothFindFirstDevice.argtypes = [c.POINTER(Search), c.POINTER(Device)]
    bt.BluetoothFindFirstDevice.restype = c.c_void_p
    bt.BluetoothFindNextDevice.argtypes = [c.c_void_p, c.POINTER(Device)]
    bt.BluetoothFindDeviceClose.argtypes = [c.c_void_p]
    search = Search(c.sizeof(Search), 1, 0, 0, 0, 0, 0, None)  # no inquiry
    dev = Device(c.sizeof(Device))
    h = bt.BluetoothFindFirstDevice(c.byref(search), c.byref(dev))
    result = set()
    if h:
        try:
            while True:
                if dev.paired and dev.name.strip().upper() in ("HIFIMAN-HM901R", "HM901R"):
                    result.add(dev.address)
                dev.size = c.sizeof(Device)
                if not bt.BluetoothFindNextDevice(h, c.byref(dev)):
                    break
            error = c.get_last_error()
        finally:
            bt.BluetoothFindDeviceClose(h)
    else:
        error = c.get_last_error()
    if error != 259:  # ERROR_NO_MORE_ITEMS
        raise c.WinError(error)
    return result


def connect(address, timeout):
    import ctypes as c
    import select
    import socket

    dst = endpoint(address)
    winsock = c.WinDLL("ws2_32")
    winsock.connect.argtypes = [c.c_size_t, c.c_void_p, c.c_int]
    link = socket.socket(32, socket.SOCK_STREAM, 3)  # AF_BTH, BTHPROTO_RFCOMM
    try:
        link.setblocking(False)
        if winsock.connect(link.fileno(), dst, len(dst)):
            error = winsock.WSAGetLastError()
            if error not in (10035, 10036):
                raise c.WinError(error)
            _, writable, failed = select.select([], [link], [link], timeout)
            if not writable or failed or link.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR):
                raise ConnectionError("SPP unavailable")
        return link
    except BaseException:
        link.close()
        raise


def open_link():
    if sys.platform != "win32":
        raise ValueError("Bluetooth SPP requires Windows")
    addresses = paired()
    if len(addresses) != 1:
        raise ValueError("Exactly one paired HM901R required")
    return connect(next(iter(addresses)), 6)
