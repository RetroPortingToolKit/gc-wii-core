/* SPDX-License-Identifier: MIT
 * Paired MX98730 controller. Register layout and EXI transaction semantics
 * checked against Dolphin's Core/HW/EXI/EXI_DeviceEthernet.{h,cpp}.
 * Each endpoint is wired only to its partner in the same session.
 */
enum { MX_CONTROL=0, MX_FILTER=1, MX_IMR=8, MX_IR=9, MX_BASE=10,
       MX_WP=22, MX_RP=24, MX_LAST=26, MX_MAC=32, MX_LINK=49,
       MX_COUNT=62, MX_FIFO=72 };
static u32 bba_word(const GcnBba* b,u32 reg) {
    return b->mx[reg] | ((u32)b->mx[reg+1] << 8);
}
static void bba_set_word(GcnBba* b,u32 reg,u32 n) {
    b->mx[reg]=(u8)n;b->mx[reg+1]=(u8)(n>>8);
}
static void bba_reset(GcnBba* b) {
    memset(b->mx,0,sizeof b->mx);
    b->mx[MX_MAC]=2;
    b->mx[MX_MAC+4]=0x47;
    b->mx[MX_MAC+5]=b->endpoint;
    b->mx[MX_LINK]=0x1e;
}
void gcn_exi_attach_bba(GcnExi* exi,GcnBba* b,u8 endpoint) {
    exi->adapter=b;
    if(!b)return;
    memset(b,0,sizeof *b);
    b->endpoint=endpoint;
    bba_reset(b);
}
static void bba_signal(GcnBba* b,u8 reason) {
    b->mx[MX_IR]|=reason;
    if(b->mx[MX_IR]&b->mx[MX_IMR])b->interrupt|=0x80;
}
static void bba_send(GcnBba* b) {
    const u32 n=bba_word(b,MX_COUNT);
    b->mx[MX_CONTROL]&=(u8)~6;
    bba_set_word(b,MX_COUNT,0);
    if(n<14 || n>sizeof b->fifo || b->queued>sizeof b->outbound-2-n) {
        bba_signal(b,0x10);
        return;
    }
    b->outbound[b->queued++]=(u8)(n>>8);
    b->outbound[b->queued++]=(u8)n;
    memcpy(b->outbound+b->queued,b->fifo,n);
    b->queued+=n;
    bba_signal(b,4);
}
void gcn_exi_bba_receive(GcnExi* exi,const u8* frame,u32 n) {
    GcnBba* b=exi->adapter;
    if(!b || !(b->mx[MX_CONTROL]&8) || n<14 || n>sizeof b->fifo)return;
    u8 accept=b->mx[MX_FILTER];
    if(!(accept&1) && memcmp(frame,b->mx+MX_MAC,6)!=0) {
        if(!(frame[0]&1))return;
        if(!memcmp(frame,"\xff\xff\xff\xff\xff\xff",6)) {
            if(!(accept&16))return;
        } else if(!(accept&4)) {
            /* The SDK subscribes to individual groups (including discovery)
             * with the six high bits of the Ethernet CRC, LSB-first input. */
            u32 crc=0xffffffffu;
            for(unsigned i=0;i<48;++i) {
                const u32 bit=(frame[i/8]>>(i%8))&1u;
                crc=(crc<<1)^(((crc>>31)^bit)?0x04c11db7u:0);
            }
            unsigned index=crc>>26;
            if(!(b->mx[0x26+index/8]&(1u<<(index%8))))return;
        }
    }
    const u32 base=bba_word(b,MX_BASE),last=bba_word(b,MX_LAST);
    const u32 wp=bba_word(b,MX_WP),rp=bba_word(b,MX_RP);
    if(!base || last>=16 || wp<base || wp>last || rp<base || rp>last)return;
    const u32 pages=last-base+1,used=(n+4+255)/256;
    if(used>=(rp>wp ? rp-wp:pages+rp-wp)) {
        bba_signal(b,0x80);
    } else {
        const u32 next=base+(wp-base+used)%pages;
        const u32 desc=next | ((n+4)<<12) | ((frame[0]&1u)<<29);
        u8* data=b->mx+wp*256;
        for(u32 i=0;i<4;i++)data[i]=(u8)(desc>>(8*i));
        const u32 space=256*(last-wp+1)-4;
        memcpy(data+4,frame,n<space?n:space);
        if(n>space)memcpy(b->mx+base*256,frame+space,n-space);
        bba_set_word(b,MX_WP,next);
        b->mx[5]=(u8)(desc>>24);
        bba_signal(b,2);
    }
    exi_update_interrupts(exi);
}
static void bba_access(GcnBba* b,u8* bytes,u32 len,bool write) {
    if(!len)return;
    if(b->region==1) {
        if(write) {
            if(b->address==2)b->mask=bytes[0];
            if(b->address==3) {
                b->interrupt&=(u8)~bytes[0];
                if(bba_word(b,MX_WP)!=bba_word(b,MX_RP))bba_signal(b,2);
            }
        } else {
            const u32 regs[]={0x04020200,0,b->mask,b->interrupt,0xd107,0x4e};
            u32 v=b->address<6 ? regs[b->address]:0;
            for(u32 i=len;i;i--){bytes[i-1]=(u8)v;v>>=8;}
        }
        b->address+=len;
        return;
    }
    if(write && b->address==MX_FIFO) {
        const u32 used=bba_word(b,MX_COUNT);
        if(used<=sizeof b->fifo && len<=sizeof b->fifo-used) {
            memcpy(b->fifo+used,bytes,len);
            bba_set_word(b,MX_COUNT,used+len);
        } else bba_signal(b,0x20);
        return;
    }
    for(u32 i=0;i<len;i++) {
        u32 reg=b->address++;
        if(reg>=sizeof b->mx){if(!write)bytes[i]=0;continue;}
        if(!write){bytes[i]=b->mx[reg];continue;}
        const u8 v=bytes[i];
        if(reg==MX_IR)b->mx[reg]&=(u8)~v;
        else if(reg==MX_CONTROL) {
            if(v&1)bba_reset(b);
            b->mx[reg]=v&0xfe;
            if(v&6)bba_send(b);
        } else if(reg!=MX_LINK && reg!=MX_COUNT && reg!=MX_COUNT+1) {
            b->mx[reg]=v;
            if(reg==MX_IMR)bba_signal(b,0);
        }
    }
}
static int bba_transfer(GcnExi* exi,const GcnExiAccess* access,u32 rw,bool dma,u32 n) {
    GcnBba* b=exi->adapter;
    GcnExiChannel* c=&exi->channels[0];
    if(!b->region && !dma && rw==1) {
        b->region=(c->data&0x80000000u)?2:1;
        b->address=b->region==2 ? (c->data>>8)&65535 : (c->data>>24)&63;
    } else if(dma) {
        const u32 address=0x80000000u|(c->mar&0x03ffffffu);
        u32 available=0;
        u8* buf=resolve(access,address,&available);
        if(!buf || n>available || n>sizeof b->mx)return 0;
        if(rw==1 ? !prepare(access,address,n,false):!before_write(access,address,n))return 0;
        bba_access(b,buf,n,rw==1);
        if(rw!=1)written(access,address,n);
    } else {
        u8 buf[4];
        for(u32 i=0;i<4;i++)buf[i]=(u8)(c->data>>(24-i*8));
        bba_access(b,buf,n,rw==1);
        if(rw!=1) {
            c->data=0;
            for(u32 i=0;i<n;i++)c->data|=(u32)buf[i]<<(24-i*8);
        }
    }
    return 1;
}
