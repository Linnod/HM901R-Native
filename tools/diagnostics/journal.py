"""Decode Native journal sectors or a saved Player API diagnostics session offline."""
import argparse
from binascii import crc32
from functools import lru_cache
import json
from pathlib import Path
from struct import unpack_from
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]

MAGIC = 0x31474C4A
TYPES = {1:'boot', 2:'checkpoint', 3:'fault', 4:'retained checkpoint'}
NATIVE_STAGES = ('unknown entry timer_started keys_ready uart_begin uart_configured '
                 'main_loop first_poll uart_rx version_request uart_tx_complete '
                 'reserved_11 sd_begin mount_begin mounted power_release reset_request '
                 'radio_a4_high radio_a4_mismatch radio_a4_low radio_a4_low_mismatch uart_failed').split()
REGS = 'exception sp exc_return cfsr hfsr mmfar bfar r0 r1 r2 r3 r12 lr pc xpsr'.split()


def checked(raw, seq=None):
    if len(raw) != 512 or crc32(raw[:508]) != unpack_from('<I', raw, 508)[0]:
        raise ValueError('Journal CRC mismatch')
    words = unpack_from('<31I', raw)
    if words[0] != MAGIC or words[4] not in TYPES or (seq is not None and words[2] != seq):
        raise ValueError('Unexpected journal page')
    return words


def line_at(elf, pc):
    if not elf.has_dwarf_info(strict=True):
        return
    dwarf = elf.get_dwarf_info()
    for cu in dwarf.iter_CUs():
        table = dwarf.line_program_for_CU(cu)
        if table is None:
            continue
        previous = None
        for row in table.get_entries():
            state = row.state
            if state is None:
                continue
            if previous and previous.address <= pc < state.address and previous.line:
                name = table.header.file_entry[previous.file-1].name.decode(errors='replace')
                return f'{Path(name).name}:{previous.line}'
            previous = None if state.end_sequence else state


@lru_cache(maxsize=1)
def symbols(build):
    elf = build.elf
    entries = []
    table = elf.get_section_by_name('.symtab')
    if table is None:
        return []
    for symbol in table.iter_symbols():
        if symbol['st_info']['type']=='STT_FUNC' and symbol['st_size']:
            start = symbol['st_value'] & ~1
            entries.append((start, start+symbol['st_size'], build.file, symbol.name, elf))
    return entries


def resolve(entries, pc):
    return [dict(module=name, function=func, offset=pc-lo, source=line_at(elf,pc))
            for lo,hi,name,func,elf in entries if lo<=pc<hi]


def uart_trace(words):
    config = words[17]
    samples = {}
    for i,phase in enumerate(('startup','running','power')):
        if not config & (1 << (16+i)):
            continue
        ms, pins, flags, fifo = words[19+4*i:23+4*i]
        samples[phase] = dict(ms=ms, gpio0b_mux=f'{pins&65535:04X}',
            b5_mux=pins>>10&3, b6_mux=pins>>12&3, clock_select=f'{pins>>16:04X}',
            route=flags&3, uart_gate=flags>>2&1, bus_gate=flags>>3&1,
            reset=flags>>4&1, irq24_enabled=flags>>5&1, irq24_pending=flags>>6&1,
            a4_pin=flags>>7&1, b5_pin=flags>>8&1, b6_pin=flags>>9&1,
            a4_mux=flags>>10&3, a4_output=flags>>12&1, a4_latch=flags>>13&1,
            lcr=flags>>16&255, ier=flags>>24 if not flags & (128<<16) else None,
            usr=f'{fifo&255:02X}', rx_nonempty=bool(fifo&8), tx_space=bool(fifo&2),
            polled_usr_or=f'{fifo>>8&255:02X}', tx_bytes_mod65536=fifo>>16)
    result = dict(divisor=config&65535 if config&(1<<19) else None,
                  rx_bytes=words[18], samples=samples)
    if config>>20:
        result['a4_reset_ms']=config>>20
    return result


NATIVE_EVENTS = ('unknown remote rx_invalid rx_timeout tx_wait card sd_read catalog play file '
                 'resource volume route gpio i2c i2c_error i2c_blocked gauge bb_phase mail '
                 'bb_error bb_timeout format i2s dma dma_error stop key stall storage replay play_error '
                 'audio_power expander power_error catalog_time bus_stop stop_wait level_retry '
                 'volume_tx uart_status uart_error uart_recovery audio_summary '
                 'bb_request bb_buffer bb_count bb_cursor bb_reply bb_reject bb_block bb_seek bb_handshake '
                 'bb_open bb_open_reply bb_metadata bb_open_wait '
                 'bb_debug bb_text bb_debug_ack i2s_clear i2s_reg i2s_wait '
                 'dma_stats dma_starve wheel bb_close audio_time clock sd_stats wheel_edge '
                 'stream_stats seek_trace wheel_stats uart_init trim flac gain battery_sample usb_init uart_drop').split()


def native_event(n, ms, code, detail):
    kind, arg = code&255, (code>>8)&255
    name = NATIVE_EVENTS[kind] if kind<len(NATIVE_EVENTS) else f'unknown_{kind}'
    e = dict(seq=n,ms=ms,event=name,count=code>>16,arg=arg,detail=detail)
    if name.startswith('i2c'):
        e.update(address=hex(arg),register=hex(detail&255),direction='read' if detail>>31 else 'write')
        if name=='i2c' or not detail>>31:
            e.update(value=(detail>>8)&255)
        if name=='i2c_error':
            flags = (detail>>16)&255
            stop = (detail>>24)&127
            e.update(errors=[label for bit,label in ((4,'TX timeout'),(8,'RX timeout'),(16,'START timeout'),
                              (32,'STOP failed'),(64,'NACK')) if flags&bit],
                     stop_failed=bool(stop or flags&32),stop_flags=stop)
    elif name=='usb_init':
        stages=('vbus host_reset session_saved sd_ready overlay_loaded emmc_checked attached '
                'bus_reset configured max_lun_requested max_lun_sent sd_command internal_command '
                'sd_read internal_read format_begin format_end max_lun_rejected '
                'probe_ready probe_failed probe_retry '
                'sd_large_begin internal_large_begin sd_large_end internal_large_end '
                'sd_large_latest internal_large_latest sd_4bit sd_fallback '
                'emmc_8bit emmc_4bit emmc_1bit '
                'sd_48mhz sd_standard sd_overlap sd_before_internal '
                'emmc_48mhz sd_dma emmc_dma sd_dma_fail emmc_dma_fail sd_hs_restored emmc_hs_restored '
                'sd_write emmc_write sd_written emmc_written out_wait out_abort write_error '
                'out_caps out_size out_ctl out_progress out_single out_resumed '
                'sd_preerase sd_no_hint sd_rx_us sd_feed_us sd_finish_us sd_samples '
                'sd_stream_us sd_buffer_us '
                'emmc_rx_us emmc_feed_us emmc_finish_us emmc_samples '
                'emmc_stream_us emmc_buffer_us').split()
        e['stage']=stages[arg] if arg<len(stages) else 'unknown'
        if arg==50:
            e.update(ghwcfg3=hex(detail),max_bytes=(1<<((detail&15)+11))-1,
                     max_packets=(1<<(((detail>>4)&7)+4))-1)
        elif arg==51:
            e.update(doeptsiz1=hex(detail),bytes_left=detail&0x7ffff,packets_left=(detail>>19)&1023)
        elif arg==52:
            e.update(doepctl1=hex(detail),enabled=bool(detail>>31),nak=bool(detail&0x20000))
        elif arg==53:
            if detail&(1<<17):
                e.update(lun=detail>>31,bank_bytes=((detail>>18)&255)*512,received=detail&131071)
            else:
                e.update(lun=detail>>31,bank_bytes=(detail>>16)&32767,received=detail&65535)
        elif 58<=arg<=60 or 64<=arg<=66:
            e['mean_us']=detail
        elif arg in (61,67):
            e['commands']=detail
        elif arg in (62,63,68,69):
            e['mean_us']=detail&0x7fffffff
            if arg in (63,69):
                e['selected']='buffered' if detail>>31 else 'stream'
        else:
            e['elapsed_us']=detail
    elif name=='battery_sample':
        reasons=('usb_interval','usb_enter','usb_charge_short','usb_charge_long','usb_exit',
                 'usb_route_error','local_interval','probe_begin','probe_end')
        reason=arg&31
        e.update(reason=reasons[reason] if reason<len(reasons) else 'unknown',
                 a2_high=bool(arg&32), vbus=bool(arg&64), valid=not (arg&128))
        if e['valid']:
            current=((detail&0xffff)^0x8000)-0x8000
            e.update(current_mA=current*0.15625, qh_raw=detail>>16)
    elif name=='gain':
        e.update(target='high' if arg else 'low', verified=not detail, failed_step=detail)
    elif name=='expander':
        e.update(address=hex(arg),before=detail&255,requested=(detail>>8)&255,
                 actual=(detail>>16)&255,mask=hex(detail>>24))
    elif name in ('audio_power','power_error'):
        e.update(elapsed_ms=detail)
        if name=='audio_power':
            e.update(step={0:'begin',28:'minimum_level',29:'ready'}.get(arg,f'expander_{arg}'))
        else:
            e.update(bus_blocked=bool(arg&128),failed_step=arg&127)
    elif name=='audio_summary':
        e.update(boot_step=arg,boot_ready=bool(detail&(1<<24)),bus_blocked=bool(detail&(1<<25)),
                 startup_ipd=[hex((detail>>shift)&255) for shift in (0,8,16)])
    elif name=='volume_tx':
        flags=(detail>>8)&127
        e.update(address='0x88',selector=arg,code=(detail&255) if arg else None,
                 transfer_ipd=hex(flags),stop_ipd=hex((detail>>16)&127),
                 tx_complete=bool(flags&4),nack=bool(flags&64),accepted=not bool(detail>>24))
    elif name=='uart_status':
        e.update(usr=hex(arg),duration_ms=detail)
    elif name=='trim':
        e.update(decoder=arg,skipped_frames=detail)
    elif name=='flac':
        fields=('max_block','error_offset','arm_write','bb_write','arm_read','bb_read',
                'arm_lpc8','bb_lpc8','arm_cached','bb_cached','residual','predictor','probe_failed',
                'hifi_verified_chunks','software_predictions','hifi_fault')
        e.update(field=fields[arg] if arg<len(fields) else 'unknown',value=detail)
        if 2<=arg<=11:
            e.update(ticks24=detail,elapsed_us=detail/24)
    elif name=='uart_init':
        e.update(attempts=arg,dlab_error=bool(detail&1),divisor_error=bool(detail&2),
                 lcr_error=bool(detail&4),fallback_requested=bool(detail&8),
                 configured=bool(detail&256),running_cpu_mhz=detail>>16)
    elif name=='uart_recovery':
        e.update(usr=hex(detail),action={1:'reset_low',2:'restart_high',3:'low_mismatch',4:'high_mismatch'}.get(arg))
    elif name=='uart_drop':
        e.update(rx_ring_dropped_bytes=detail)
    elif name=='uart_error':
        e.update(usr=hex(detail),lsr=hex(arg),errors=[label for bit,label in
                 ((2,'overrun'),(4,'parity'),(8,'framing'),(16,'break'),(128,'fifo')) if arg&bit])
    elif name=='level_retry':
        e.update(retry=arg,delay_ms=detail)
    elif name=='stop_wait':
        e.update(address=hex(arg),transfer_ipd=hex(detail&127),first_stop_ipd=hex((detail>>8)&127),
                 elapsed_us=detail>>16)
    elif name=='bus_stop':
        e.update(address=hex(arg),ipd=hex(detail),stop_seen=bool(detail&32),nack=bool(detail&64))
    elif name=='catalog':
        e.update(state=dict(enumerate('idle check walk tags verify ready cancelled failed'.split())).get(arg))
        if arg==7:
            e.update(reason=dict(enumerate('unknown io bad_crc no_copy limit folder changed busy'.split())).get(detail))
        else:
            e.update(tracks=detail)
    elif name=='card' and arg==2:
        code_ff = detail & 255
        reason = (detail >> 8) & 255
        param = (detail >> 16) & 255
        e.update(mount_reason={0:'f_mount',1:'already_mounted',2:'unsupported_fs',
                               3:'unsupported_exfat_cluster',4:'unsupported_sector_size',
                               5:'ntfs_detected'}.get(reason,f'reason_{reason}'),
                 fresult=code_ff,mount_param=param)
    elif name=='catalog_time':
        e.update(duration_ms=detail)
    elif name=='play_error':
        e.update(step={1:'prepare',2:'volume',3:'local_source',4:'decoder_begin',5:'stream',6:'software_read'}.get(arg))
    elif name=='format':
        e.update(pcm_bits=arg,pcm_rate_hz=detail)
    elif name=='stream_stats':
        e.update(counter={0:'codec',1:'blocks',2:'frames',3:'file_bytes',4:'file_ticks24',5:'buffered_bytes',
                          6:'mail_empty_poll_ms',7:'min_queue_bytes',8:'max_queue_bytes',9:'window_ms',10:'convert_ticks24'}.get(arg))
    elif name=='seek_trace':
        e.update(action={0:'sent',1:'queued',2:'ack_ticks24',3:'file_position',4:'file_ticks24',
                         5:'rejected',6:'timeout',7:'retry',8:'cursor',9:'discard_pcm',
                         10:'ape_prefix_samples',11:'ape_ready_ticks24',12:'mp3_seek_byte',
                         13:'mp3_ready_byte',14:'mp3_rejected',15:'mp3_error_abs',
                         16:'mp3_end_byte',17:'mp3_sync_limit_byte',18:'mp3_read_error_byte'}.get(arg))
    elif name=='wheel_stats':
        e.update(counter={0:'edges',1:'queued',2:'hold',3:'bounce',4:'overflow'}.get(arg))
    elif name=='dma_stats':
        e.update(counter={0:'transfers',1:'irq6',2:'poll_recovery',3:'empty_restarts',4:'dma_window_frames',5:'transition_padding_frames'}.get(arg))
    elif name=='dma_starve':
        e.update(queued=arg,max_empty_us=detail/24)
    elif name=='wheel':
        e.update(step=1 if arg else -1,level=detail)
    elif name=='bb_close':
        e.update(command='0x75',phase_id=arg,parameter=hex(detail))
    elif name=='clock':
        e.update(field={0:'entry_cpu_mhz',1:'running_cpu_mhz',2:'pll_con1',3:'clock_select',
                        4:'sd_source',5:'sd_divider',6:'pll_result'}.get(arg))
        if arg==6:
            e.update(result={0:'unchanged',1:'lock_timeout',2:'verified_72',3:'rate_rejected',4:'verified_96',5:'verified_120',6:'verified_144'}.get(detail))
    elif name=='sd_stats':
        e.update(counter={0:'sectors_read',1:'cmd18',2:'cache_hits',3:'read_ticks24',4:'read_kib_s',
                          5:'direct_sectors',6:'open_fat_sectors',7:'bus_width_bits',8:'bus_mhz'}.get(arg))
    elif name=='wheel_edge':
        e.update(edges=arg,hold=bool(detail&4096),direction_high=bool(detail&(1<<20)))
    elif name=='audio_time':
        e.update(task={0:'prepare',1:'resource_crc',2:'max_file_request',3:'max_pcm_work',4:'decoder_to_dma',
                       5:'file_open',6:'open_sd',7:'open_fat',8:'format_probe',9:'volume_route',
                       10:'decoder_begin',11:'decoder_to_audio_dma',12:'open_to_audio_dma',
                       13:'overlay_read',14:'overlay_crc',15:'codec_open',16:'codec_open_reads',
                       17:'codec_seek'}.get(arg),
                 elapsed_us=detail/24)
    elif name=='i2s':
        if arg in (16,24):
            e.update(action='bluetooth',bits=arg,rate_hz=detail)
        else:
            e.update(action={0:'stop',1:'configured',2:'setup_failed',3:'tx_clear_stuck'}.get(arg),rate_hz=detail)
    elif name=='i2s_clear':
        e.update(stage={0:'before_clear',1:'after_poll',2:'after_pll',3:'after_setup',
                        4:'after_xfer',5:'after_wait',6:'dma_timeout'}.get(arg),
                 register=hex(detail),tx_pending=bool(detail&1))
    elif name=='i2s_reg':
        e.update(address={0:'40180020',1:'40180084',2:'401800c0',3:'40090200',4:'40090214',
                          5:'40030008',6:'40030010',7:'4003001c',8:'600003a0'}.get(arg),value=hex(detail))
    elif name=='i2s_wait':
        e.update(stage={0:'initial_poll',1:'tx_start'}.get(arg),elapsed_us=detail/24)
    elif name=='bb_debug':
        e.update(channel=3,command='0x5',pointer=hex(detail),phase_id=arg)
    elif name=='bb_text':
        e.update(offset=arg,text=detail.to_bytes(4,'little').rstrip(b'\0').decode('ascii','replace'))
    elif name=='bb_debug_ack':
        e.update(channel=3,command='0x6',result=0,captured_bytes=arg,requests_before_ack=detail)
    elif name=='bb_open':
        e.update(trigger={0:'ack',1:'ack_timeout',2:'late_ack'}.get(arg),phase_elapsed_ms=detail)
    elif name=='bb_open_wait':
        e.update(phase={2:'file_wait',3:'open_wait'}.get(arg),file_requests=detail)
    elif name=='bb_open_reply':
        e.update(command=hex(arg),parameter=hex(detail),
                 response={2:'open_error',3:'open_complete',15:'cursor_set',17:'cursor_get'}.get(arg,'unexpected'))
    elif name=='bb_metadata':
        e.update(field={1:'duration_ms',2:'bitrate',7:'pcm_address',11:'decode_error'}.get(arg))
    elif name=='bb_handshake':
        e.update(command=hex(arg))
        if arg==0x65:
            e.update(file_bytes=detail)
        else:
            e.update(early_requests=detail)
    elif name=='bb_reject':
        reasons='unknown descriptor handle seek_mode buffer read command phase block format frames'.split()
        e.update(reason=reasons[arg] if arg<len(reasons) else 'unknown',value=hex(detail))
    elif name=='bb_request':
        e.update(command=hex(arg),parameter=hex(detail))
    elif name=='bb_reply':
        e.update(command=hex(arg),result=detail)
    elif name=='bb_buffer':
        e.update(handle=arg,address=hex(detail))
    elif name=='bb_count':
        e.update(handle=arg,requested_bytes=detail)
    elif name=='bb_cursor':
        e.update(handle=arg,position=detail)
    elif name=='bb_seek':
        e.update(mode=arg,offset=detail)
    elif name=='bb_block':
        e.update(channels=arg,frames=detail)
    elif name in ('bb_phase','bb_timeout','bb_error'):
        e.update(phase=dict(enumerate('off reset_wait file_wait open_wait stream seek_wait'.split())).get(arg))
    elif name=='gauge':
        e.update(ready=bool(arg),fstat=detail if detail<2**31 else detail-2**32)
    return e


def decode(raw, *, build=None):
    w = checked(raw)
    seq, fault, kind, version, crc, slot, tick, music, folder, track, task, op, head, lost = w[2:16]
    result = dict(sequence=seq, kind=TYPES[kind], release=str(version), installation_id=w[1], crc=f'{crc:08X}',
                  slot=slot, tick=tick, music=f'{music:08X}', folder=folder, track=track,
                  task=f'{task:08X}', last_op=f'{op:02X}', head=head, lost=lost, events=[])
    if build:
        build.label(result,version,crc)
    if kind == 2 and w[16]:
        result['utc'] = w[16]
        result['ref_ms'] = w[17]
    if kind == 4 and w[16]==0x31543255:
        result['uart2'] = uart_trace(w)
    if kind == 3:
        result['previous_fault'] = fault
        result['exception'] = {3:'HardFault',4:'MemManage',5:'BusFault',6:'UsageFault'}.get(w[16],'unknown')
        result['registers'] = {k:f'{v:08X}' for k,v in zip(REGS, w[16:])}
        entries = symbols(build) if build and build.matches(version,crc) else []
        result['pc'] = resolve(entries,w[29]&~1)
        result['lr_call_site'] = resolve(entries,(w[28]&~1)-2)
    for i in range(24):
        n = head-23+i
        entry = raw[124+i*16:138+i*16]
        tag = int.from_bytes(entry[:4],'little')
        if n>0 and tag==0xfc000000+(n&0xffffff):
            result['events'].append(native_event(n,*unpack_from('<III',raw,128+i*16)))
        elif n>0 and tag==0xfd000000+(n&0xffffff):
            when, stage = unpack_from('<II',entry,4)
            name = NATIVE_STAGES[stage] if stage<len(NATIVE_STAGES) else f'unknown_{stage}'
            result['events'].append(dict(seq=n,tick=when,event='native_stage',stage=name))
        elif n>0 and tag==0xfe000000+(n&0xffffff):
            when, command = unpack_from('<II',entry,4)
            result['events'].append(dict(seq=n,tick=when,event='native_device_error',op=command))
    return result


def changes(rows):
    # A cleared request byte and advancing time are not new events. Never
    # merge across a missing sector, reboot, fault or warm page.
    previous = prior_state = None
    for row in rows:
        state = {k:v for k,v in row.items() if k not in ('sequence','tick','last_op')}
        duplicate = (previous is not None and row['kind']=='checkpoint' and
                     row['sequence']==previous['sequence']+1 and state==prior_state and
                     row['last_op'] in ('00',previous['last_op']))
        previous, prior_state = row, state
        if not duplicate:
            yield row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--file', type=Path, required=True, help='Saved journal sectors or diagnostics binary')
    parser.add_argument('--build', type=Path, help='Player checks.json for verified fault symbols')
    parser.add_argument('--changes', action='store_true', help='Collapse repeated checkpoints')
    args = parser.parse_args()
    path = args.file
    data = path.read_bytes()
    build = None
    if args.build:
        from tools.player.identity import Publication
        build = Publication(args.build)
    from tools.player.scenarios import SESSION_MAGIC, report as session_report
    if len(data) >= 4 and unpack_from('<I',data)[0] == SESSION_MAGIC:
        session = session_report(0, data, build=build)
        rows = session['pages']
    else:
        if not data or len(data)%512:
            parser.error('Expected complete journal sectors')
        rows = [decode(data[n:n+512],build=build) for n in range(0,len(data),512)]
        session = None
    out = ROOT/'out/journal'
    out.mkdir(parents=True,exist_ok=True)
    rows.sort(key=lambda x:x['sequence'])
    if args.changes:
        rows = list(changes(rows))
        if session:
            session['pages'] = rows
    report = out/(path.name+('.changes.json' if args.changes else '.json'))
    report.write_text(json.dumps(session or rows,indent=2)+'\n',encoding='utf8')
    for row in rows:
        for event in row['events']:
            if 'ms' in event and ('error' in event['event'] or event['event'] in ('bb_timeout','i2c_blocked')):
                print(event)
        if row['kind']=='fault':
            pc = row['registers']['pc']
            locations = ', '.join(f"{item['function']} ({item['source'] or item['module']})"
                                  for item in row['pc'])
            print(f"#{row['sequence']} {row['exception']} PC {pc} {locations or 'unresolved'}")
    print(report)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError) as exc:
        sys.exit(f'Journal read failed: {exc}')
