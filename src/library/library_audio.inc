// Native-only technical fields. The text reader has already finished, so
// reuse its cache and cursor space. An unknown box or codec leaves zeros.
static int audio_descriptor(const BYTE **p,const BYTE **end,unsigned type)
{
    const BYTE *q=*p;
    if (q==*end || *q++!=type) return 0;
    unsigned n=0;
    for (unsigned i=0;i<4 && q<*end;i++) {
        unsigned b=*q++;
        n=n*128+(b&127);
        if (!(b&128)) {
            if (n>(unsigned)(*end-q)) return 0;
            *p=q; *end=q+n;
            return 1;
        }
    }
    return 0;
}

// 'mp4a' alone does not identify AAC. Require the AudioSpecificConfig
// inside the MPEG-4 ES and DecoderConfig descriptors.
static void library_aac(Technical *r,const BYTE *p,const BYTE *end)
{
    if (!audio_descriptor(&p,&end,3) || end-p<3) return;
    unsigned flags=p[2];
    p+=3;
    for (unsigned bit=128;bit>=32;bit>>=1) if (flags&bit) {
        if (p==end) return;
        unsigned skip=bit==64 ? 1u+*p : 2;
        if (skip>(unsigned)(end-p)) return;
        p+=skip;
    }
    if (!audio_descriptor(&p,&end,4) || end-p<13 ||
        (p[0]!=0x40 && (p[0]<0x66 || p[0]>0x68))) return;
    unsigned bps=audio_be(p+9);
    p+=13;
    if (!audio_descriptor(&p,&end,5) || end-p<2) return;
    unsigned asc=boxes_be16(p), object=asc>>11, index=asc>>7&15, channels=asc>>3&15;
    if ((!object || object>6) && object!=17 && object!=23 && object!=29) return;
    static const unsigned rates[]={96000,88200,64000,48000,44100,32000,24000,
                                   22050,16000,12000,11025,8000,7350};
    r->codec=9;
    r->bps=bps;
    if (index<13) r->rate=rates[index];
    if (index==15 && end-p>=5) {
        r->rate=audio_be(p+1)>>7&0xffffff;
        channels=p[4]>>3&15;
    }
    if ((object==5 || object==29) && index<13 && end-p>=3) {
        unsigned extension=(p[1]&7)*2+(p[2]>>7);
        if (extension<13) r->rate=rates[extension];
        if (object==29 && channels==1) channels=2;
    }
    if (channels<=7) r->channels=channels==7 ? 8 : channels;
}

static void library_sample(Technical *r,const BYTE *p,unsigned n,unsigned available)
{
    if (n<44 || !audio_be(p+4)) return;
    p+=8; n-=8;
    unsigned length=audio_be(p);
    if (length<36 || length>available-8) return;
    if (n>length) n=length;
    int alac=!memcmp(p+4,"alac",4);
    if (!alac && memcmp(p+4,"mp4a",4)) return;
    unsigned version=boxes_be16(p+16);
    unsigned at=36+(version==1 ? 16 : version==2 ? 36 : 0);
    while (at+8<=n) {
        const BYTE *q=p+at;
        unsigned size=audio_be(q);
        if (size<8) return;
        if (!memcmp(q+4,"wave",4)) {
            if (size<n-at) n=at+size;
            at+=8;
            continue;
        }
        if (size>n-at) return;
        if (alac && !memcmp(q+4,"alac",4) && size>=36) {
            r->codec=10;
            r->bits=q[17];
            r->channels=q[21];
            r->bps=audio_be(q+28);
            r->rate=audio_be(q+32);
            return;
        }
        if (!alac && !memcmp(q+4,"esds",4) && size>=12) {
            library_aac(r,q+12,q+size);
            return;
        }
        at+=size;
    }
}

static void library_asf(Technical *r,const BYTE *p,unsigned n)
{
    static const BYTE file[]={0xa1,0xdc,0xab,0x8c,0x47,0xa9,0xcf,0x11,0x8e,0xe4,0,0xc0,0x0c,0x20,0x53,0x65};
    static const BYTE stream[]={0x91,7,0xdc,0xb7,0xb7,0xa9,0xcf,0x11,0x8e,0xe6,0,0xc0,0x0c,0x20,0x53,0x65};
    static const BYTE audio[]={0x40,0x9e,0x69,0xf8,0x4d,0x5b,0xcf,0x11,0xa8,0xfd,0,0x80,0x5f,0x5c,0x44,0x2b};
    if (n>=104 && !memcmp(p,file,16)) {
        uint64_t ms=audio_div(ld_64(p+64),10000), preroll=ld_64(p+80);
        if (ms>preroll && ms-preroll<=UINT32_MAX) r->ms_low=ms-preroll;
    } else if (n>=96 && !memcmp(p,stream,16) && !memcmp(p+24,audio,16) &&
               ld_32(p+64)>=18 && ld_32(p+64)<=ld_32(p+16)-78) {
        p+=78;
        unsigned codec=ld_16(p);
        if (codec<0x160 || codec>0x163) return;
        r->codec=12;
        if (ld_16(p+2)<=255) r->channels=p[2];
        r->rate=ld_32(p+4);
        if (ld_32(p+8)<=UINT32_MAX/8) r->bps=ld_32(p+8)*8;
        if (ld_16(p+14)<=64) r->bits=p[14];
    }
}

static unsigned library_audio_turn(void)
{
    Technical *r=&probe_job.record;
    if (r->container!=8 && r->container!=10) return FS_OK;
    enum { AT, DEPTH, ENDS, SCALE=ENDS+6, LOW, HIGH, BOXES };
    unsigned *s=tags.state;
    if (scan.found!=3) {
        scan.found=3;
        memset(s,0,sizeof tags.state);
        s[ENDS]=tags.size;
        tags.needed=0;
        return FS_MORE;
    }
    // At most one cache miss per turn. Skip mdat, artwork and sample tables
    // by their declared sizes without reading the data that follows them.
    for (unsigned i=0;i<32;i++) {
        unsigned at=s[AT], depth=s[DEPTH], end=s[ENDS+depth];
        if (at==end && depth) { --s[DEPTH]; continue; }
        if (end-at<8 || s[BOXES]>=512) return FS_OK;
        unsigned n=end-at>128 ? 128 : end-at;
        const BYTE *p=tag_get(at,n);
        if (!p) {
            unsigned rc=probe_sector(tags.needed-1);
            if (rc==FS_LIMIT) return FS_OK;
            if (rc) return rc;
            tag_remember(tags.needed-1);
            tags.needed=0;
            return FS_MORE;
        }
        ++s[BOXES];
        if (r->container==10) {
            if (n<24 || ld_32(p+20)) return FS_OK;
            unsigned size=ld_32(p+16);
            if (size<24 || size>end-at) return FS_OK;
            if (!at) {
                if (size<30) return FS_OK;
                s[ENDS]=size;
                s[AT]=30;
            } else {
                library_asf(r,p,n<size ? n : size);
                s[AT]+=size;
            }
            continue;
        }
        static const char path[]="moovtrakmdiaminfstbl";
        unsigned size=audio_be(p), header=8;
        if (!size) size=end-at;
        if (size==1) {
            if (n<16 || audio_be(p+8)) return FS_OK;
            size=audio_be(p+12);
            header=16;
        }
        if (size<header || size>end-at) return FS_OK;
        s[AT]+=size;
        n=(n<size ? n : size)-header;
        if (depth<5 && !memcmp(p+4,path+4*depth,4)) {
            if (depth==1) s[SCALE]=0;
            s[ENDS+(++s[DEPTH])]=s[AT];
            s[AT]=at+header;
        } else if (depth==3 && !memcmp(p+4,"mdhd",4) && n>=20) {
            p+=header;
            if (!p[0]) { s[SCALE]=audio_be(p+12); s[LOW]=audio_be(p+16); s[HIGH]=0; }
            else if (p[0]==1 && n>=32) {
                s[SCALE]=audio_be(p+20); s[LOW]=audio_be(p+28); s[HIGH]=audio_be(p+24);
            }
        } else if (depth==5 && !memcmp(p+4,"stsd",4)) {
            library_sample(r,p+header,n,size-header);
            if (r->codec) {
                if (s[SCALE] && s[SCALE]<0x80000000 && (s[LOW]!=UINT32_MAX || s[HIGH]))
                    audio_time(r,((uint64_t)s[HIGH]<<32)|s[LOW],s[SCALE]);
                return FS_OK;
            }
        }
    }
    return FS_MORE;
}
