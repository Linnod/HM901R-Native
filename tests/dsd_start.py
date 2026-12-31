"""Verify that DSF storage order cannot introduce a startup transient."""
from struct import pack


def check_dsd_start(run):
    # A continuous alternating bit stream cancels exactly in a symmetric
    # even-length FIR, including the first five frames that use history.
    frames=7
    for ratio in (32,64):
        for order,byte in ((1,0xaa),(8,0x55)):
            plane=bytes([byte])*(frames*ratio//8)
            payload=plane.ljust(4096,b'\0')*2
            header=pack('<4sQQQ4sQ6IQII4sQ',b'DSD ',28,92+len(payload),0,
                        b'fmt ',52,1,0,2,2,88200*ratio,order,frames*ratio,
                        4096,0,b'data',12+len(payload))
            run(9,header+payload,bytes(frames*8),exact=True)
