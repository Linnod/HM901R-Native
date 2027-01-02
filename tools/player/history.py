"""Export validated Native battery curves and health snapshots to JSON."""
import argparse
from contextlib import closing
import json
from pathlib import Path
from struct import unpack_from
import sys
import time
import zlib

if __name__ == "__main__":
    root = Path(__file__).resolve().parents[2]
    sys.path[:0] = [str(root), str(root / "local")]

from tools.player import api
from tools.player.client import Client, Spp, Transport
from tools.player.windows import open_link


def info(client):
    result=client.call('GET_BATTERY_HISTORY_INFO')
    result['phase']=['initial','discovery','verify','first','ready','fault','clearing'][result['phase']]
    return result


def page(client,installation,ring,pos):
    for attempt in range(10):
        try:
            raw=client.call('GET_BATTERY_HISTORY',ring,pos)['data']
            break
        except api.Rejected as exc:
            if exc.status!='ERROR' or attempt==9 or client.state['playback']!=1:
                raise
            time.sleep(.025)
    magic,owner,p,prev,fw,count,gap,lost=unpack_from('<4sIQQIBBH',raw)
    crc=unpack_from('<I',raw,508)[0]
    if (zlib.crc32(raw[:508])!=crc or owner!=installation or magic!=[b'BCT1',b'BHT1'][ring]
            or p!=pos or not 1<=p-prev<=16 or not 1<=count<=(1 if ring else 19)
            or gap>1 or any(raw[32+count*(62 if ring else 24):508])):
        raise ValueError('Inconsistent sector')
    result=dict(position=p,previous=prev,firmware=f'{fw:08X}',
                gap=bool(gap),lost=lost,crc=f'{crc:08X}',records=[])
    def point(utc,ticks,flags,**values):
        if (utc and not 1577836800<=utc<4102444800 or flags&0x8000 or flags&3==3 or
                result['records'] and flags&0x4000):
            raise ValueError('Invalid history record')
        result['records'].append(dict(utc=utc or None,ticks=None if ticks==0xffffffff else ticks,
                                      flags=flags,first=bool(flags&0x4000),**values))
    if ring:
        utc,ticks,flags,reason=unpack_from('<IIHH',raw,32)
        if not 1<=reason<=15: raise ValueError('Invalid health reason')
        gauge=api.response('GET_BATTERY',bytes([0x12,0])+raw[44:94])
        point(utc,ticks,flags,reason=reason,gauge=gauge)
    else:
        for i in range(count):
            utc,ticks,rep,vf,v,cur,avg,cap,qh,flags=unpack_from('<IIHHHhhHHH',raw,32+i*24)
            point(utc,ticks,flags,rep_pct=rep/256,vf_pct=vf/256,
                mv=v*0.078125,ma=cur*0.15625,avg_ma=avg*0.15625,remaining_mah=cap/2,qh=qh)
    return result

def read(client,installation,limit):
    status=info(client)
    if status['installation_id']!=installation:
        raise ValueError('Installation changed during export')
    result=dict(installation=installation,info=status)
    if status['phase']!='ready': return result
    for ring,name in enumerate(('curve','health')):
        pos=status[name]
        result[name]=[]
        while pos and len(result[name])<limit and status[name]-pos<(8144 if ring else 24528):
            item=page(client,installation,ring,pos)
            result[name].append(item)
            pos=item['previous']
    return result

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pages',type=int,default=0,help='Newest pages per ring')
    parser.add_argument('--save',type=Path)
    args=parser.parse_args()
    if args.pages<0: parser.error('Expected a nonnegative page count')
    with closing(open_link()) as sock:
        c=Client(Transport(Spp(sock),interval=0.003)).open()
        ota=c.call('GET_OTA_STATUS')
        result=read(c,ota['installation_id'],args.pages)
        result['state']=c.state
    if args.save:
        args.save.write_text(json.dumps(result,indent=2)+'\n',encoding='utf8')
    print(json.dumps(result))
if __name__=='__main__': main()
