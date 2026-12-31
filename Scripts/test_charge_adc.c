/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host test with MdePkg/Include, MdePkg/Include/X64 and tb710fuPkg/Include. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#undef NULL
#include <Uefi.h>
#define _PCD_GET_MODE_8_PcdAdc5Sid 0
#define _PCD_GET_MODE_8_PcdPmicChargerSid 7
#define _PCD_GET_MODE_16_PcdAdc5Base 0x9000
#include <Library/Tb710fuAdc5.h>

// Model the mailbox independently of the implementation's register names.
// An EOC_CLR write only stages the mask. PBS consumes it on a clear-only
// request. A channel-1 indication and misleading STATUS1.EOC are deliberate.
enum fault {
    GOOD, STALE_EOC, NOT_READY, NO_ACCESS, STATUS_IO, NO_EOC, BAD_READ, BAD_CLEAR,
    LATE_CLEAR, STUCK_CLEAR, SECOND_TRIGGER, SECOND_TIMEOUT, SECOND_READ,
    REQ_BUSY, REQ_IO, EOC_IO, CONFIG_IO, SECOND_CONFIG, CLEAR_CHANNEL, CLEAR_TRIGGER,
    FAULT_BEFORE, FAULT_ON_SECOND, FAULT_ON_CLEAR, LAST_CLEAR,
    OLD_EOC, OLD_REQ, LATE_CONVERSION, LATE_ACK, LATE_FINAL_EOC,
    RESTORE_BUSY, RESTORE_PENDING, RESTORE_READ, RESTORE_WRITE, RESTORE_STOP,
    PARTIAL_CONFIG, SECOND_BUSY, CHANGED_RESERVED
};
static enum fault fault;
static unsigned writes, waited;
static int fallback, strict;
static UINT16 first, second;
static UINT8 initial[7], channel=0x11;
struct adc {
    unsigned configured, triggered, reads, clears, delay, request_reads, fault_clears;
    int low_seen, idle, busy, eoc, error, stage, clear_only;
    int finished, rechecked, restored;
    UINT8 config[7];
};
static struct adc banks[2];

static struct adc *bank(UINT8 sid, UINT16 addr) {
    assert(sid==0 && ((addr>>8)==0x90 || (!strict && (addr>>8)==0x91)));
    return &banks[(addr>>8)-0x90];
}
static enum fault state(struct adc *b) {
    return fallback && b==banks+1 ? GOOD : fault;
}
UINTN EFIAPI MicroSecondDelay(UINTN us) {
    waited+=(unsigned)us;
    return us;
}
EFI_STATUS EFIAPI Tb710fuPmicRead8(UINT8 sid,UINT16 addr,UINT8 *value) {
    struct adc *b=bank(sid,addr);
    enum fault f=state(b);
    if (f==NO_ACCESS) return EFI_ACCESS_DENIED;
    switch (addr & 255) {
    case 0x45:
        if (strict && !b->request_reads) {
            b->eoc=(f==STALE_EOC || f==OLD_EOC || f==OLD_REQ);
            b->error=(f==FAULT_BEFORE);
        }
        *value=(f==NOT_READY || (b->finished && f==RESTORE_BUSY) ||
                (f==RESTORE_STOP && b->restored))?0x81:1;
        break;
    case 0xe5:
        assert(strict);
        if (f==REQ_IO) return EFI_DEVICE_ERROR;
        ++b->request_reads;
        if (f==REQ_BUSY || (f==OLD_REQ && b->request_reads<=3) || b->busy>0 ||
            (f==RESTORE_PENDING && b->finished) || (f==SECOND_BUSY && b->triggered==2)) {
            if (b->busy) --b->busy;
            *value=1;
        } else {
            *value=0;
            b->idle=1;
            if (b->finished) b->rechecked=1;
        }
        break;
    case 0x46:
        if (f==STATUS_IO && b->triggered) return EFI_DEVICE_ERROR;
        if (strict) assert(b->idle);
        // The global EOC bit must neither authorize a stale reading nor be
        // necessary when channel 0 itself has signalled completion.
        *value=(b->error?0x80:0) | (!strict || f==NO_EOC || f==SECOND_TIMEOUT);
        break;
    case 0x4a:
        assert(strict && b->idle);
        if (f==EOC_IO) return EFI_DEVICE_ERROR;
        if (b->delay && !--b->delay) b->eoc=!b->eoc;
        *value=2 | b->eoc;
        if (!b->eoc) b->low_seen=1;
        if (!b->eoc && b->reads==2 && b->clears>=2) {
            b->finished=1;
            if(f==CHANGED_RESERVED) {
                b->config[3]^=1;
                b->config[4]^=8;
                b->config[6]^=0x80;
            }
        }
        break;
    default:
        assert((addr&255)>=0x4f && (addr&255)<=0x55);
        if (f==CONFIG_IO) return EFI_ACCESS_DENIED;
        if(f==RESTORE_READ && b->finished && (addr&255)==0x52) return EFI_DEVICE_ERROR;
        *value=b->config[(addr&255)-0x4f];
    }
    return EFI_SUCCESS;
}
EFI_STATUS EFIAPI Tb710fuPmicWrite16(UINT8 sid,UINT16 addr,UINT16 value) {
    struct adc *b=bank(sid,addr);
    unsigned ix=(addr&255)-0x4f;
    assert(!strict || (b->idle && b->low_seen && !b->eoc && !b->stage && !b->error));
    assert(ix==b->configured && ix<=4);
    if(state(b)==SECOND_CONFIG && b->triggered==1) return EFI_DEVICE_ERROR;
    if(state(b)==PARTIAL_CONFIG && ix==4) return EFI_DEVICE_ERROR;
    b->config[ix]=value&255;
    b->config[ix+1]=value>>8;
    b->configured+=2;
    ++writes;
    return EFI_SUCCESS;
}
EFI_STATUS EFIAPI Tb710fuPmicWrite8(UINT8 sid,UINT16 addr,UINT8 value) {
    struct adc *b=bank(sid,addr);
    enum fault f=state(b);
    ++writes;
    assert(!strict || b->idle);
    switch(addr&255) {
    case 0x52: case 0x53: case 0x55:
        if (b->configured!=6 || (addr&255)!=0x55) {
            assert(strict && b->idle && (!b->finished || b->rechecked));
            assert(f!=RESTORE_BUSY && f!=RESTORE_PENDING && f!=SECOND_BUSY);
            assert(!(f==RESTORE_STOP && b->restored));
            if(f==RESTORE_WRITE && (addr&255)==0x52) return EFI_ACCESS_DENIED;
            b->config[(addr&255)-0x4f]=value;
            b->rechecked=0;
            ++b->restored;
            break;
        }
        b->config[6]=value;
        ++b->configured;
        break;
    case 0x4b:
        assert(value==1 && !b->stage && b->eoc && b->reads==b->triggered);
        if (f==BAD_CLEAR || (f==LAST_CLEAR && b->triggered==2)) return EFI_DEVICE_ERROR;
        b->stage=0x4b;
        break;
    case 0x4e:
        assert(value==1 && !b->stage && b->error);
        b->stage=0x4e;
        break;
    case 0x50:
        assert(value==0 && b->stage && !b->clear_only);
        if(f==CLEAR_CHANNEL) return EFI_DEVICE_ERROR;
        b->clear_only=1;
        b->config[1]=0;
        break;
    case 0xe5:
        assert(value==1);
        b->idle=0;
        if(b->stage) {
            assert(b->clear_only && !b->config[1] && !b->configured);
            if(f==CLEAR_TRIGGER) return EFI_DEVICE_ERROR;
            if(b->stage==0x4e) {
                b->error=0;
                ++b->fault_clears;
            } else {
                ++b->clears;
                if(f==LATE_CLEAR) b->delay=4;
                else if(f!=STALE_EOC && f!=STUCK_CLEAR) b->eoc=0;
                if(f==LATE_ACK) b->busy=3;
                if(f==FAULT_ON_CLEAR) b->error=1;
            }
            b->stage=b->clear_only=0;
            break;
        }
        assert(b->configured==7 && b->config[0]==7 && b->config[1]==0x80 &&
               b->config[2]==1 && b->config[5]==channel);
        if(strict) {
            assert(b->config[3]==((initial[3]&0xc3)|0x28));
            assert(b->config[4]==((initial[4]&0x78)|0x80));
            assert(b->config[6]==(initial[6]&0xf0));
        } else {
            assert(b->config[3]==(initial[3]|((initial[3]&0x30)?0:8)));
            assert(b->config[4]==(initial[4]|0x80));
            assert(b->config[6]==(initial[6]&0x0f));
        }
        assert(b->triggered==b->reads && (!strict || b->low_seen));
        assert(b->triggered<2);
        if (f==SECOND_TRIGGER && b->triggered==1) return EFI_DEVICE_ERROR;
        b->low_seen=0;
        b->configured=0;
        ++b->triggered;
        b->eoc=(f!=NO_EOC && !(f==SECOND_TIMEOUT && b->triggered==2));
        if(f==LATE_CONVERSION) b->busy=3;
        if(f==LATE_FINAL_EOC && b->triggered==2) {b->eoc=0;b->delay=50;}
        if(f==FAULT_ON_SECOND && b->triggered==2) b->error=1;
        break;
    default: assert(0);
    }
    return EFI_SUCCESS;
}
EFI_STATUS EFIAPI Tb710fuPmicRead16(UINT8 sid,UINT16 addr,UINT16 *value) {
    struct adc *b=bank(sid,addr);
    enum fault f=state(b);
    assert((addr&255)==0x5c && b->triggered==b->reads+1);
    assert(!strict || (b->idle && b->eoc && !b->error));
    if(f==BAD_READ || (f==SECOND_READ && b->triggered==2)) return EFI_DEVICE_ERROR;
    ++b->reads;
    *value=(b->reads==1)?first:second;
    return EFI_SUCCESS;
}
static EFI_STATUS sample(enum fault wanted,int retry,int fresh,UINT16 a,UINT16 b) {
    UINT16 code=0xffff;
    fault=wanted;
    memset(banks,0,sizeof banks);
    memcpy(banks[retry].config,initial,sizeof initial);
    writes=waited=0;
    fallback=retry;
    strict=fresh;
    first=a;
    second=b;
    EFI_STATUS rc=Adc5ReadChannel(channel,fresh,&code);
    if(fresh && wanted!=RESTORE_BUSY && wanted!=RESTORE_PENDING && wanted!=SECOND_BUSY &&
       wanted!=RESTORE_READ && wanted!=RESTORE_WRITE && wanted!=RESTORE_STOP) {
        assert(banks[0].config[3]==(initial[3]^(wanted==CHANGED_RESERVED?1:0)));
        assert(banks[0].config[4]==(initial[4]^(wanted==CHANGED_RESERVED?8:0)));
        assert(banks[0].config[6]==(initial[6]^(wanted==CHANGED_RESERVED?0x80:0)));
    }
    if(EFI_ERROR(rc)) {
        assert(code==0xffff);
    } else {
        struct adc *used=&banks[retry];
        assert(code==(fresh?b:a));
        assert(used->reads==(fresh?2u:1u) && used->triggered==used->reads);
        if(fresh) {
            assert(used->clears==2u+(wanted==OLD_EOC || wanted==OLD_REQ));
            assert(used->idle && used->low_seen && !used->eoc && !used->stage);
        }
    }
    return rc;
}
#define test(f) sample((f),0,1,8670,4817)
int main(void) {
    assert(AdcCodeToMicrovolts(4817)*16/1000==5000);
    // Prove the simulator won't forgive a missing mailbox operation.
    strict=1;
    banks[0].eoc=banks[0].idle=1;
    assert(!Tb710fuPmicWrite8(0,0x904b,1) && banks[0].eoc);
    assert(!Tb710fuPmicWrite8(0,0x9050,0) && banks[0].eoc);
    assert(!Tb710fuPmicWrite8(0,0x90e5,1) && !banks[0].eoc && !banks[0].triggered);
    assert(!EFI_ERROR(test(GOOD)) && writes==18 && banks[0].restored==2);
    assert(!EFI_ERROR(test(OLD_EOC)) && waited==100);
    assert(!EFI_ERROR(test(OLD_REQ)) && waited==400);
    assert(test(STALE_EOC)==EFI_NO_RESPONSE && waited==15000 && !banks[0].triggered);
    assert(test(NOT_READY)==EFI_NOT_READY && !writes && waited==15000);
    assert(test(REQ_BUSY)==EFI_NOT_READY && !writes && waited==15000);
    assert(test(NO_ACCESS)==EFI_ACCESS_DENIED && !writes && !waited);
    assert(test(REQ_IO)==EFI_DEVICE_ERROR && !writes);
    assert(test(STATUS_IO)==EFI_DEVICE_ERROR && !banks[0].reads);
    assert(test(EOC_IO)==EFI_DEVICE_ERROR && !writes);
    assert(test(CONFIG_IO)==EFI_ACCESS_DENIED && !writes);
    assert(test(NO_EOC)==EFI_TIMEOUT && waited==50000 && !banks[0].reads);
    assert(test(BAD_READ)==EFI_DEVICE_ERROR);
    assert(test(BAD_CLEAR)==EFI_DEVICE_ERROR);
    assert(!EFI_ERROR(test(LATE_CLEAR)) && waited==600);
    assert(!EFI_ERROR(test(LATE_ACK)) && waited==600);
    assert(!EFI_ERROR(test(LATE_CONVERSION)) && waited==6000);
    assert(!EFI_ERROR(test(LATE_FINAL_EOC)) && waited==49000);
    assert(test(STUCK_CLEAR)==EFI_NO_RESPONSE && waited==15000 && banks[0].triggered==1);
    assert(test(SECOND_CONFIG)==EFI_DEVICE_ERROR && banks[0].triggered==1);
    assert(test(SECOND_TRIGGER)==EFI_DEVICE_ERROR);
    assert(test(SECOND_TIMEOUT)==EFI_TIMEOUT && waited==50000);
    assert(test(SECOND_READ)==EFI_DEVICE_ERROR);
    assert(test(CLEAR_CHANNEL)==EFI_DEVICE_ERROR && banks[0].eoc);
    assert(test(CLEAR_TRIGGER)==EFI_DEVICE_ERROR && banks[0].eoc);
    assert(test(LAST_CLEAR)==EFI_DEVICE_ERROR && banks[0].reads==2);
    assert(test(FAULT_BEFORE)==EFI_PROTOCOL_ERROR && banks[0].fault_clears==1 && !banks[0].triggered);
    assert(test(FAULT_ON_SECOND)==EFI_PROTOCOL_ERROR && banks[0].fault_clears==1 && banks[0].reads==1);
    assert(test(FAULT_ON_CLEAR)==EFI_PROTOCOL_ERROR && banks[0].fault_clears==1 && banks[0].reads==1);
    // Neither an invalid discarded sample nor an invalid final sample is evidence.
    assert(sample(GOOD,0,1,0x8000,4817)==EFI_COMPROMISED_DATA && banks[0].reads==1);
    assert(sample(GOOD,0,1,4817,0xffff)==EFI_COMPROMISED_DATA && banks[0].reads==2);
    // Legacy calls retain their single trigger and original fallback.
    assert(!EFI_ERROR(sample(NO_ACCESS,1,0,4817,0)));
    assert(!EFI_ERROR(sample(GOOD,0,0,4817,0)) && writes==6);
    // Both directions of mux contamination, including a stale plausible 15 V.
    assert(!EFI_ERROR(sample(GOOD,0,1,14450,0)));
    assert(!EFI_ERROR(sample(GOOD,0,1,0,4817)));
    // Sweep all values of each control byte including unrelated bit fields.
    for(unsigned i=0;i<=255;i++){
        initial[3]=(UINT8)i;
        initial[4]=(UINT8)(i^0xa5);
        initial[6]=(UINT8)(255-i);
        assert(!EFI_ERROR(test(GOOD)));
        assert(!EFI_ERROR(sample(GOOD,0,0,4817,0)) && !banks[0].restored);
    }
    initial[3]=0x28;initial[4]=0x80;initial[6]=0x00;
    assert(!EFI_ERROR(test(GOOD)) && writes==16 && !banks[0].restored);
    initial[3]=0x15;initial[4]=0x4f;initial[6]=0x2c;
    assert(!EFI_ERROR(test(GOOD)) && writes==19 && banks[0].restored==3);
    assert(!EFI_ERROR(test(CHANGED_RESERVED)) && banks[0].restored==3);
    assert(test(PARTIAL_CONFIG)==EFI_DEVICE_ERROR && !banks[0].triggered && banks[0].restored==1);
    assert(test(RESTORE_BUSY)==EFI_NOT_READY && !banks[0].restored && waited==15000);
    assert(test(RESTORE_PENDING)==EFI_NOT_READY && !banks[0].restored && waited==15000);
    assert(test(SECOND_BUSY)==EFI_NOT_READY && !banks[0].restored && waited==65000);
    assert(test(RESTORE_STOP)==EFI_NOT_READY && banks[0].restored==1);
    assert(test(RESTORE_READ)==EFI_DEVICE_ERROR && banks[0].restored==2);
    assert(test(RESTORE_WRITE)==EFI_ACCESS_DENIED && banks[0].restored==2);
    // Same absolute-calibration setup for reference, VBAT and USB measurements.
    channel=0x00;assert(!EFI_ERROR(sample(GOOD,0,1,4817,0)));
    channel=0x01;assert(!EFI_ERROR(sample(GOOD,0,1,0,19267)));
    assert(AdcCodeToMicrovolts(19267)/1000==1250);
    channel=0x8f;assert(!EFI_ERROR(sample(GOOD,0,1,19267,20552)));
    assert(AdcCodeToMicrovolts(20552)*3/1000==4000);
    channel=0x11;
    memset(initial,0,sizeof initial);
    puts("PASS ADC5 SDAM0 CH0, clear-only handshake, mux discard, bounded faults and legacy single pass");
    puts("PASS ADC5 absolute calibration, 256 initial settings, reserved bits, safe restore, USB/REF/VBAT");
    return 0;
}
