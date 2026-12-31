"""Read Native LED settings or test the independent Bluetooth indicator."""
from contextlib import closing
from functools import reduce
from operator import xor
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
if __name__ == "__main__":
    sys.path[:0] = [str(ROOT), str(ROOT / "local")]
from tools.player import api
from tools.player.client import Client
from tools.player.transport import Spp, Transport
from tools.player.windows import open_link


class RadioLED:
    """Direct CSR GAIA control, outside the HM901R Player API tunnel."""

    def __init__(self, link):
        self.link = link
        self.buffer = bytearray()

    def _need(self, count, end):
        while len(self.buffer) < count:
            left = end - time.monotonic()
            if left <= 0:
                raise TimeoutError("No response from GAIA.")
            part = self.link.recv(left)
            if not part:
                raise ConnectionError("Connection lost.")
            self.buffer.extend(part)

    def control(self, enabled=None):
        # Only GET_LED_CONTROL and SET_LED_CONTROL, never LED configuration.
        if enabled is None:
            request = bytes.fromhex("ff010000000a0287")
        else:
            request = bytes.fromhex("ff010001000a0207") + bytes([bool(enabled)])
        self.link.sendall(request)
        end = time.monotonic() + 2
        while True:
            self._need(8, end)
            header = self.buffer[:8]
            if header[:2] != b"\xff\x01" or header[2] > 1:
                raise ValueError("Invalid GAIA header.")
            size = 8 + header[3] + header[2]
            self._need(size, end)
            frame = self.buffer[:size]
            del self.buffer[:size]
            if header[2] and reduce(xor, frame):
                raise ValueError("Invalid GAIA checksum.")
            if header[4:] != b"\x00\x0a\x82" + request[7:8]:
                continue
            print("GAIA", frame.hex(" ").upper())
            payload = frame[8:8+header[3]]
            if not payload:
                raise ValueError("Missing GAIA response status.")
            if payload[0]:
                if payload[0] == 1:
                    raise ValueError("The radio does not support this command.")
                raise ValueError(f"The radio returned status {payload[0]:02X}.")
            if enabled is None:
                if len(payload) != 2 or payload[1] > 1:
                    raise ValueError("Unknown GAIA LED state.")
                return bool(payload[1])
            return


def radio_test(link):
    led = RadioLED(link)
    print("Checking the Bluetooth LED...")
    if not led.control():
        print("The radio reports that the LED is already off.")
        if input("Press 1 to turn it on or Enter to exit > ").strip() != "1":
            return
        led.control(True)
        if not led.control():
            raise ValueError("The radio did not confirm that the LED is on.")
        print("The radio confirmed that the LED is on.")
        return
    print("The radio reports that the LED is on.")
    print("Watch the blue LED on the front. The PC will turn it back on after five seconds.")
    print("If the connection drops, run the test again, press B and then 1 to restore the LED.")
    if input("Press Enter to turn it off for five seconds or 0 to exit > ").strip():
        return
    try:
        led.control(False)
        if led.control():
            raise ValueError("The radio reports that the LED is still on.")
        print("The radio confirmed that the LED is off. Watch the LED.")
        time.sleep(5)
    finally:
        print("Turning the LED back on...")
        led.control(True)
        if not led.control():
            raise ValueError("The radio did not confirm that the LED is on.")
        print("The radio confirmed that the LED is on.")


def main():
    print("HM901R LED test\n")
    print("Disconnect headphones, amplifiers and line-out cables. Stop playback on all devices.")
    print("Close other controllers and keep the player in Bluetooth mode.")
    print("Press B to test the blue Bluetooth LED directly through the radio.")
    print("Press Enter to read the player LED settings.")
    mode = input("B / Enter / 0 to exit > ").strip().lower()
    if mode == "b":
        try:
            with closing(open_link()) as sock:
                radio_test(Spp(sock))
        except (KeyboardInterrupt, EOFError, OSError, ValueError) as error:
            print(f"Bluetooth test stopped. {error}")
            print("If the blue LED is still off, reconnect with B and press 1 when prompted.")
        input("Press Enter to exit > ")
        return
    if mode:
        return
    with closing(open_link()) as sock:
        settings = Client(Transport(Spp(sock))).open().call("GET_LED_SETTINGS")
    duration = settings["duration_s"]
    for key, label in (("gain_mode", "Gain"), ("output_mode", "Output"), ("usb_mode", "USB DAC")):
        modes = ("off", f"{duration} s after switching", "on while active")
        print(label, "—", modes[settings[key]])
    for key, label in (("charge_led", "Charging"), ("library_led", "Library scan")):
        print(label, "—", "on" if settings[key] else "off")
    input("Press Enter to exit > ")


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, EOFError):
        print("\nExiting.")
    except (api.Rejected, OSError, ValueError) as error:
        print(error)
        sys.exit(1)
