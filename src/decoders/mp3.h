/* Layer III framing, seeking and PCM on BB. */
#pragma once

static int mp3_frame_hdr(const uint8_t *h, unsigned *rate, unsigned *bitrate,
                         unsigned *spf, unsigned *size, unsigned *channels)
{
    if (h[0]!=0xff || (h[1]&0xe0)!=0xe0) return 0;
    unsigned ver=(h[1]>>3)&3, layer=(h[1]>>1)&3;
    unsigned br_i=(h[2]>>4)&15, sr_i=(h[2]>>2)&3, pad=(h[2]>>1)&1;
    if (ver==1 || layer!=1 || br_i==0 || br_i==15 || sr_i==3) return 0;
    static const uint16_t sr_tab[3][3]={
        {44100,48000,32000}, // MPEG-1
        {22050,24000,16000}, // MPEG-2
        {11025,12000,8000},  // MPEG-2.5
    };
    static const uint16_t br_v1[15]={0,32,40,48,56,64,80,96,112,128,160,192,224,256,320};
    static const uint16_t br_v2[15]={0,8,16,24,32,40,48,56,64,80,96,112,128,144,160};
    unsigned v_idx=ver==3 ? 0 : ver==2 ? 1 : 2;
    unsigned sr=sr_tab[v_idx][sr_i];
    unsigned br=(ver==3 ? br_v1[br_i] : br_v2[br_i])*1000u;
    unsigned samples=ver==3 ? 1152u : 576u;
    unsigned fsize=(ver==3 ? 144u : 72u)*br/sr+pad;
    if (fsize<4 || fsize>MP3_MAX_FRAME) return 0;
    if (rate) *rate=sr;
    if (bitrate) *bitrate=br;
    if (spf) *spf=samples;
    if (size) *size=fsize;
    if (channels) *channels=((h[3]>>6)&3)==3 ? 1u : 2u;
    return 1;
}

static int mp3_fill(void)
{
    Mp3Arena *a=MP3_ARENA;
    if (a->buf_pos) {
        unsigned rem=a->buf_len-a->buf_pos;
        memmove(a->inbuf,a->inbuf+a->buf_pos,rem);
        a->buf_len=rem;
        a->buf_pos=0;
    }
    while (a->buf_len<MP3_INBUF_BYTES && stream->position<a->end_pos) {
        unsigned left=a->end_pos-stream->position;
        unsigned room=MP3_INBUF_BYTES-a->buf_len;
        unsigned want=room<left ? room : left;
        if (want>4096) want=4096;
        if (!read_exact(a->inbuf+a->buf_len,want)) return 0;
        a->buf_len+=want;
        if (a->buf_len>=4096) break;
    }
    if (stream->position==a->end_pos) memset(a->inbuf+a->buf_len,0,MAD_BUFFER_GUARD);
    return 1;
}

static void mp3_parse_vbr(const uint8_t *frame, unsigned fsize, unsigned ver_mpeg1, unsigned ch)
{
    Mp3Arena *a=MP3_ARENA;
    unsigned xoff=ver_mpeg1 ? (ch==1 ? 21u : 36u) : (ch==1 ? 13u : 21u);
    if (xoff+8<=fsize && (!memcmp(frame+xoff,"Xing",4) || !memcmp(frame+xoff,"Info",4))) {
        a->tag_size=fsize;
        unsigned flags=be32(frame+xoff+4), p=xoff+8;
        if ((flags&1) && p+4<=fsize) {
            // Xing counts audio frames only. Continuous raw synthesis also
            // emits the metadata frame, before the usual codec delay.
            unsigned count=be32(frame+p);
            if (count) a->total_mp3_frames=count+1u;
            p+=4;
        }
        if ((flags&2) && p+4<=fsize) {
            a->audio_bytes=be32(frame+p);
            p+=4;
        }
        if ((flags&7)==7 && p+100<=fsize && a->total_mp3_frames &&
            a->audio_bytes>fsize && a->audio_bytes<=a->end_pos-a->base && !frame[p]) {
            // A straight line inside the quantization bins carries more
            // precision than interpolation between their lower edges.
            int linear=1;
            for (unsigned i=1;i<=100;i++) {
                unsigned v=i==100 ? 256u : frame[p+i];
                if (v-frame[p+i-1]>32u) return; // decreasing or implausible jump
                int err=(int)(v*100)-(int)(i*256);
                if (err < -110 || err > 10) linear=0;
            }
            if (!linear) {
                memcpy(a->toc,frame+p,100);
                a->has_toc=1;
            }
        }
        return;
    }
    if (36+26<=fsize && !memcmp(frame+36,"VBRI",4)) {
        a->audio_bytes=be32(frame+36+10);
        a->total_mp3_frames=be32(frame+36+14);
    }
}

static int mp3_header(void)
{
    Mp3Arena *a=MP3_ARENA;
    memset(a,0,__builtin_offsetof(Mp3Arena,inbuf));
    mp3_reset(&a->decoder);

    uint8_t h[10];
    if (!read_exact(h,10)) return 0;
    unsigned pos=0;
    if (!memcmp(h,"ID3",3) && h[3]>=2 && h[3]<=4) {
        unsigned len=0;
        for (unsigned i=6;i<10;i++) {
            if (h[i]&128) return 0;
            len=len*128+h[i];
        }
        pos=10+len+(h[3]==4 && (h[5]&16) ? 10u : 0u);
    }
    unsigned end=stream->size;
    if (end>pos+128 && file_seek(end-128)) {
        uint8_t tag[3];
        if (read_exact(tag,3) && !memcmp(tag,"TAG",3)) end-=128;
    }
    if (pos>=end || !file_seek(pos)) return 0;
    a->base=pos;
    a->end_pos=end;

    unsigned rate=0, br=0, spf=0, fsize=0, ch=0;
    int found=0;
    for (unsigned pass=0;pass<16 && !found;pass++) {
        if (!mp3_fill()) return 0;
        unsigned i=0;
        for (;i+4<=a->buf_len;i++) {
            const uint8_t *p=a->inbuf+i;
            if (!mp3_frame_hdr(p,&rate,&br,&spf,&fsize,&ch)) continue;
            // Preserve a split candidate across refills. The Xing table and
            // the next sync word must come from this file, even after a seek.
            if (i+fsize+4>a->buf_len && stream->position<a->end_pos) break;
            if (i+fsize>a->buf_len) continue;
            unsigned next;
            if (i+fsize+4<=a->buf_len &&
                (!mp3_frame_hdr(p+fsize,&next,0,0,0,0) || next!=rate)) continue;
            a->base=stream->position-(a->buf_len-i);
            mp3_parse_vbr(p,fsize,(p[1]&0x18)==0x18,ch);
            found=1;
            break;
        }
        a->buf_pos=i;
        if (stream->position>=a->end_pos) break;
    }
    if (!found || !rate || !spf) return 0;
    // Xing/VBRI describes the compressed extent. Trailing tags or storage
    // padding are outside its coordinates. Keep physical EOF for playback.
    if (a->audio_bytes<=fsize || a->audio_bytes>a->end_pos-a->base)
        a->audio_bytes=a->end_pos-a->base;
    if (a->total_mp3_frames) {
        uint64_t total=(uint64_t)a->total_mp3_frames*spf;
        a->total_frames=total>0x7fffffffu ? 0x7fffffffu : (unsigned)total;
    } else {
        // Without Xing/VBRI a single high-bitrate opening frame can bias
        // every seek towards EOF. Average the headers already in memory.
        unsigned count=1;
        for (unsigned i=a->buf_pos+fsize;i+4<=a->buf_len;) {
            unsigned hz,bps,n;
            if (!mp3_frame_hdr(a->inbuf+i,&hz,&bps,0,&n,0) || hz!=rate) break;
            br+=bps;
            ++count;
            i+=n;
        }
        uint64_t est=(uint64_t)a->audio_bytes*8u*rate*count/br;
        a->total_frames=est>0x7fffffffu ? 0x7fffffffu : (unsigned)est;
    }
    if (!a->total_frames) return 0;

    // Inspect several audio headers already resident at OPEN. Some encoders
    // use a different rate for the metadata packet. Fixed unpadded streams
    // also exist, even where the nominal frame length is fractional.
    unsigned bps=0, packets=0, padded=0;
    for (unsigned i=a->buf_pos+a->tag_size;i+4<=a->buf_len;) {
        unsigned hz,b,n;
        if (!mp3_frame_hdr(a->inbuf+i,&hz,&b,0,&n,0) || hz!=rate) break;
        if (bps && b!=bps) { packets=0; break; }
        bps=b;
        packets++;
        padded+=(a->inbuf[i+2]>>1)&1u;
        i+=n;
    }
    if (packets>=3) {
        unsigned scale=bps*(spf/8);
        if (!padded && packets*(scale%rate)>=rate) scale-=scale%rate;
        if (padded==packets && packets*(rate-scale%rate)>=rate && scale%rate)
            scale+=rate-scale%rate;
        if (!a->total_mp3_frames) a->cbr=scale;
        else {
            unsigned count=a->total_mp3_frames-(a->tag_size!=0);
            uint64_t bytes=(uint64_t)count*scale/rate+a->tag_size;
            if (bytes+2>=a->audio_bytes && bytes<=a->audio_bytes+2ull)
                a->cbr=scale;
        }
    }
    a->spf=spf;
    a->index_step=(1u+a->total_frames/spf/MP3_INDEX_SIZE)*spf;
    a->offsets[0]=a->base;
    sw.stride=!a->total_mp3_frames;
    a->sync_start=a->base;
    stream->rate=rate;
    stream->bits=MAD_F_FRACBITS+1;
    sw.frames=a->total_frames;
    return 1;
}

static unsigned mp3_history(void)
{
    // Minimum payload after CRC and stereo side info is 58 bytes in
    // MPEG-1, one byte in MPEG-2. The reservoir holds up to 511/255 bytes.
    // Two more frames restore overlap and synthesis filter history.
    return (MP3_ARENA->spf==1152 ? 9u : 255u)+2u;
}

// If the destination contradicts a CBR opening, sampling that same opening
// again would repeat the error. Probe predicted frame pairs to estimate
// where the constant-rate run ends. Only used without a frame count.
static int mp3_prefix(unsigned frame)
{
    Mp3Arena *a=MP3_ARENA;
    unsigned base=a->base+a->tag_size, low=0, high=frame;
    for (unsigned tries=0;tries<20 && low+1<high;tries++) {
        unsigned mid=low+(high-low)/2;
        uint64_t off=(uint64_t)mid*a->cbr/stream->rate;
        if (off+MP3_MAX_FRAME+8>a->end_pos-base) { high=mid; continue; }
        if (!file_seek(base+(unsigned)off-2) || !read_exact(a->inbuf,MP3_MAX_FRAME+8)) return 0;
        unsigned i=0;
        for (;i<=4;i++) {
            unsigned hz,bps,n,b;
            const uint8_t *p=a->inbuf+i;
            if (mp3_frame_hdr(p,&hz,&bps,0,&n,0) && hz==stream->rate &&
                bps*(a->spf/8)/hz==a->cbr/hz &&
                mp3_frame_hdr(p+n,&hz,&b,0,0,0) && hz==stream->rate && b==bps) {
                low=mid;
                a->prefix_frames=mid+1;
                a->prefix_bytes=(unsigned)off-2+i+n;
                break;
            }
        }
        if (i>4) high=mid;
    }
    return 1;
}

// Estimate an untagged stream once, only on the first distant seek. A
// smooth taper limits the influence of a partial bitrate cycle at either
// edge. 96 Layer III frames occupy at most 138240 bytes.
static int mp3_sample_mean(void)
{
    Mp3Arena *a=MP3_ARENA;
    if (!file_seek(a->base+a->tag_size+a->prefix_bytes)) return 0;
    a->buf_pos=a->buf_len=0;
    uint64_t sum=0;
    unsigned weights=0;
    for (unsigned i=1;i<=96;i++) {
        if (a->buf_len-a->buf_pos<MP3_MAX_FRAME && !mp3_fill()) return 0;
        unsigned hz,n;
        if (a->buf_len-a->buf_pos<4 ||
            !mp3_frame_hdr(a->inbuf+a->buf_pos,&hz,0,0,&n,0) ||
            hz!=stream->rate || n>a->buf_len-a->buf_pos) break;
        unsigned w=i*(97-i);
        w*=w;
        sum+=(uint64_t)n*w;
        weights+=w;
        a->buf_pos+=n;
    }
    if (!weights) return 0;
    a->mean_q12=(unsigned)((sum<<12)/weights);
    return 1;
}

// A constant local slope from a known endpoint must pass through every
// intervening quantization bin. Intersect the slopes in Q16, stopping at
// the first incompatible bin. Otherwise use the local interpolation.
static unsigned mp3_toc_fit(uint64_t scaled, unsigned count, unsigned fallback)
{
    Mp3Arena *a=MP3_ARENA;
    int reverse=scaled>(uint64_t)count*50;
    if (reverse) scaled=(uint64_t)count*100-scaled;
    unsigned low=0, high=256u<<16, j=1;
    for (;j<100;j++) {
        unsigned y=reverse ? 255u-a->toc[100-j] : a->toc[j];
        unsigned l=(y<<16)/j, h=((y+1)<<16)/j;
        if (l>high || h<low) break;
        if (l>low) low=l;
        if (h<high) high=h;
    }
    if (j<=8 || scaled>(uint64_t)(j-1)*count) return fallback;
    unsigned q=(unsigned)(scaled*((low+high)/2)/count);
    return reverse ? (256u<<16)-q : q;
}

// Keep the fractional TOC coordinate through the final byte conversion.
// Interior Xing bins represent truncated positions. Center the bins but
// preserve the two known endpoints.
static unsigned mp3_guess(unsigned frame)
{
    Mp3Arena *a=MP3_ARENA;
    unsigned k=frame-(a->tag_size!=0);
    uint64_t offset;
    if (a->cbr && (!a->mean_q12 || k<a->prefix_frames))
        offset=(uint64_t)k*a->cbr/stream->rate+a->tag_size;
    else if (a->has_toc) {
        unsigned count=a->total_mp3_frames-1;
        uint64_t scaled=(uint64_t)k*100;
        unsigned i=scaled/count;
        if (i>=100) return a->end_pos-1;
        unsigned lo=i ? 2*a->toc[i]+1u : 0;
        unsigned hi=i<99 ? 2*a->toc[i+1]+1u : 512u;
        unsigned q=(lo<<15)+(unsigned)(((scaled%count)*(hi-lo)<<15)/count);
        offset=(uint64_t)mp3_toc_fit(scaled,count,q)*a->audio_bytes>>24;
    } else if (a->total_mp3_frames)
        offset=a->tag_size+(uint64_t)k*(a->audio_bytes-a->tag_size)/
               (a->total_mp3_frames-(a->tag_size!=0));
    else offset=((uint64_t)(k-a->prefix_frames)*a->mean_q12>>12)+a->tag_size+a->prefix_bytes;
    return offset>=a->end_pos-a->base ? a->end_pos-1 : a->base+(unsigned)offset;
}

// Find a chain of matching headers around a predicted frame boundary.
// Retain the preceding packets in the normal input buffer for reservoir
// and filter warm-up. No inferred ordinal can extend the exact index.
static int mp3_window(unsigned frame, unsigned sample)
{
    Mp3Arena *a=MP3_ARENA;
    unsigned guess=mp3_guess(frame);
    unsigned start=guess-a->base>12288 ? guess-12288 : a->base;
    unsigned len=a->end_pos-start;
    if (len>MP3_INBUF_BYTES) len=MP3_INBUF_BYTES;
    if (!file_seek(start) || !read_exact(a->inbuf,len)) return 0;
    a->buf_len=len;
    memset(a->inbuf+len,0,MAD_BUFFER_GUARD);
    unsigned first=0, count=0, nearest=0, distance=~0u, local_bps=0;
    for (unsigned i=0;i+4<=len;) {
        unsigned rate,n,bps;
        if (a->inbuf[i]!=0xff || !mp3_frame_hdr(a->inbuf+i,&rate,&bps,0,&n,0) ||
            rate!=stream->rate || n>len-i) {
            if (count>=3 && start+i>guess) break;
            if (count>=3) first=i;
            i=++first;
            count=local_bps=0;
            distance=~0u;
            continue;
        }
        unsigned pos=start+i;
        if (!count) local_bps=bps;
        if (bps!=local_bps) local_bps=0;
        unsigned d=pos>guess ? pos-guess : guess-pos;
        if (d<distance) { nearest=count; distance=d; }
        count++;
        i+=n;
        if (start+i==a->base+a->audio_bytes && count>=3 &&
            a->total_mp3_frames>frame && a->total_mp3_frames-frame<=count-2u)
            nearest=count-(a->total_mp3_frames-frame);
    }
    if (count<3 || nearest<2) return 0;
    if (a->cbr && !a->mean_q12 && (!local_bps || distance>2 ||
        (local_bps*(a->spf/8))/stream->rate!=a->cbr/stream->rate)) return -1;
    a->buf_pos=first;
    a->sync_start=start+first;
    a->target=nearest*a->spf+sample;
    a->cursor=0;
    a->approximate=1;
    return 1;
}

static int mp3_seek_prepare(unsigned target_frame)
{
    Mp3Arena *a=MP3_ARENA;
    if (a->total_mp3_frames && target_frame>=a->total_frames) return 0;
    unsigned back=mp3_history()*a->spf;
    unsigned slot=target_frame>back ? (target_frame-back)/a->index_step : 0;
    if (slot>a->indexed) slot=a->indexed;
    unsigned pos=a->offsets[slot];
    a->target=target_frame;
    a->cursor=slot*a->index_step;
    a->buf_len=a->buf_pos=a->pcm_off=a->pcm_ready=0;
    a->approximate=a->eof=0;
    a->seeking=1;
    a->sync_start=pos;
    a->rejected=a->last_error=0;
    if (target_frame>a->counted && target_frame-a->cursor>96u*a->spf) {
        if (!a->total_mp3_frames && !a->cbr && !a->mean_q12 && !mp3_sample_mean()) return 0;
        int found=mp3_window(target_frame/a->spf,target_frame%a->spf);
        if (found<0) {
            if (a->total_mp3_frames) a->cbr=0;
            else if (!mp3_prefix(target_frame/a->spf-(a->tag_size!=0)) || !mp3_sample_mean()) return 0;
            found=mp3_window(target_frame/a->spf,target_frame%a->spf);
        }
        if (!found) return 0;
    } else if (!file_seek(pos)) return 0;
    seek_trace(12,a->sync_start);
    mp3_reset(&a->decoder);
    return 1;
}

static void mp3_sync_trace(unsigned reason, unsigned pos)
{
    Mp3Arena *a=MP3_ARENA;
    if (a->rejected) seek_trace(14,a->rejected);
    if (a->last_error) seek_trace(15,a->last_error);
    seek_trace(reason,pos);
    a->rejected=a->last_error=0;
}

// For the last two warm-up frames libmad needs the tail of the preceding
// main data, excluding headers, optional CRC and side information. Avoid
// synthesizing every frame crossed while indexing a new part of the file.
static void mp3_seed(const uint8_t *p, unsigned size)
{
    Mp3Arena *a=MP3_ARENA;
    unsigned mono=(p[3]>>6)==3;
    unsigned side=a->spf==1152 ? (mono ? 17u : 32u) : (mono ? 9u : 17u);
    unsigned bytes=size-4u-(p[1]&1 ? 0u : 2u)-side;
    unsigned limit=a->spf==1152 ? 511u : 255u;
    unsigned keep=a->decoder.input.md_len;
    uint8_t *buf=a->decoder.reservoir;
    if (bytes>limit) bytes=limit;
    if (keep>limit-bytes) {
        memmove(buf,buf+keep-(limit-bytes),limit-bytes);
        keep=limit-bytes;
    }
    memcpy(buf+keep,p+size-bytes,bytes);
    a->decoder.input.md_len=keep+bytes;
}

static int mp3_decode_frame(void)
{
    Mp3Arena *a=MP3_ARENA;
    const unsigned lookahead=MP3_MAX_FRAME+MAD_BUFFER_GUARD;
    // Bound work per foreground pass, independently of the input end.
    for (unsigned tries=0;tries<192;tries++) {
        if (a->buf_len-a->buf_pos<lookahead && stream->position<a->end_pos) {
            if (!mp3_fill()) {
                mp3_sync_trace(18,stream->position);
                return 0;
            }
        }
        unsigned avail=a->buf_len-a->buf_pos;
        unsigned pos=stream->position-avail;
        if (pos-a->sync_start>=65536u) {
            mp3_sync_trace(17,pos);
            return 0;
        }
        const uint8_t *ptr=a->inbuf+a->buf_pos;
        unsigned off=0;
        while (off+4<=avail && (ptr[off]!=0xff || (ptr[off+1]&0xe0)!=0xe0)) ++off;
        if (off+4>avail) {
            if (stream->position>=a->end_pos) {
                mp3_sync_trace(16,stream->position);
                a->eof=1;
                // SYS must not promote a guessed timeline to a known duration.
                stream->frames=a->approximate ? 0 : a->cursor;
                return 1;
            }
            a->buf_pos=a->buf_len-3;
            return 1;
        }
        a->buf_pos+=off;
        pos+=off;
        avail-=off;
        if (avail<lookahead && stream->position<a->end_pos) continue;
        ptr+=off;
        unsigned rate,size;
        // A sync word can occur in payload or padding. During recovery
        // confirm the next boundary too, allowing bitrate changes.
        if (!mp3_frame_hdr(ptr,&rate,0,0,&size,0) ||
            rate!=stream->rate || size>avail ||
            (pos!=a->sync_start && avail>=size+4 &&
             (!mp3_frame_hdr(ptr+size,&rate,0,0,0,0) || rate!=stream->rate))) {
            ++a->buf_pos;
            ++a->rejected;
            continue;
        }
        unsigned slot=a->indexed+1;
        if (!a->approximate && a->cursor>a->counted) a->counted=a->cursor;
        if (!a->approximate && a->cursor==slot*a->index_step) {
            // An untagged VBR stream can outlive its initial estimate.
            if (slot==MP3_INDEX_SIZE) {
                for (unsigned j=1;j<MP3_INDEX_SIZE/2;j++) a->offsets[j]=a->offsets[j*2];
                a->index_step*=2;
                slot/=2;
            }
            a->offsets[slot]=pos;
            a->indexed=slot;
        }
        unsigned skip=a->target>a->cursor ? a->target-a->cursor : 0;
        if (skip>=3u*a->spf) {
            if (skip<(mp3_history()+1u)*a->spf) mp3_seed(ptr,size);
            a->buf_pos+=size;
            a->cursor+=a->spf;
            a->sync_start=pos+size;
            continue;
        }
        enum mad_error err=mp3_decode(&a->decoder,ptr,size);
        if (err) {
            a->last_error=err;
            // Reservoir underflow consumes a complete warm-up frame.
            a->buf_pos+=err==MAD_ERROR_BADDATAPTR ? size : 1u;
            ++a->rejected;
            continue;
        }
        a->buf_pos+=size;
        a->cursor+=a->spf;
        a->sync_start=pos+size;
        if (skip>=a->spf) continue;
        if (a->seeking || a->rejected) mp3_sync_trace(13,pos);
        a->seeking=0;
        a->pcm_off=skip;
        a->pcm_ready=a->decoder.synth.pcm.length;
        return 1;
    }
    return 1;
}
