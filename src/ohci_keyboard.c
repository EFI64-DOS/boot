// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// UEFI menu fallback for firmware without an OHCI bus driver.
// One direct-attached boot keyboard, one outstanding TD, no interrupts.
#include "ohci_keyboard.h"

enum {
    CONTROL=4, COMMAND=8, STATUS=12, DISABLE=20, HCCA=24, CONTROL_HEAD=32,
    INTERVAL=52, PERIODIC_START=64, HUB_A=72, HUB_STATUS=80, PORT=84,
    OPERATIONAL=128, CONTROL_LIST=16, PERIODIC=4, DONE=2, FATAL=16,
    DATA0=2<<24, DATA1=3<<24, IN_PID=2<<19, OUT_PID=1<<19, ROUND=1<<18
};

typedef struct { volatile UINT32 flags, tail, head, next; } Endpoint;
typedef struct { volatile UINT32 flags, buffer, next, end; } Transfer;
typedef struct {
    UINT32 periodic[32];
    UINT32 frame;
    volatile UINT32 done;
    UINT8 reserved[120];
    Endpoint control, input;
    Transfer td[2];
    UINT16 setup[4];
    UINT8 report[8], config[1024];
} Dma;
_Static_assert(__builtin_offsetof(Dma,control)==256 && sizeof(Dma)<=4096,"OHCI layout");

static EFI_GUID pciGuid=EFI_PCI_IO_PROTOCOL_GUID;
static struct {
    EFI_BOOT_SERVICES *bs;
    EFI_HANDLE image, handle;
    EFI_PCI_IO_PROTOCOL *pci;
    UINT64 attributes;
    Dma *dma;
    EFI_PHYSICAL_ADDRESS bus;
    VOID *mapping;
    BOOLEAN mapped, enabled, started, failed;
    UINTN index, port;
    UINT8 previous[8];
} kb;

static UINT32 readReg(UINTN offset) {
    UINT32 v=0;
    if (EFI_ERROR(kb.pci->Mem.Read(kb.pci,EfiPciIoWidthUint32,0,offset,1,&v))) kb.failed=TRUE;
    return v;
}
static void writeReg(UINTN offset,UINT32 v) {
    if (EFI_ERROR(kb.pci->Mem.Write(kb.pci,EfiPciIoWidthUint32,0,offset,1,&v))) kb.failed=TRUE;
}
static UINT32 addr(const VOID *p) {
    return (UINT32)(kb.bus + ((const UINT8 *)p-(const UINT8 *)kb.dma));
}

// Rotate the dummy tail only after the controller has written back the
// previous completion. A single common buffer keeps all TDs within one page.
static void submit(Endpoint *ep,UINT32 flags,VOID *buf,UINTN size) {
    Transfer *td=&kb.dma->td[kb.index];
    kb.index^=1;
    td->flags=0xf0000000u|flags;
    td->buffer=size?addr(buf):0;
    td->end=size?addr(buf)+size-1:0;
    td->next=addr(&kb.dma->td[kb.index]);
    __asm__ volatile("sfence" ::: "memory");
    ep->tail=td->next;
}

static int completion(void) {
    UINT32 status=readReg(STATUS);
    if (kb.failed || (status&FATAL)) { kb.failed=TRUE; return -1; }
    if (!(status&DONE)) return 0;
    Transfer *td=&kb.dma->td[kb.index^1];
    kb.pci->Flush(kb.pci);
    if ((kb.dma->done&~15u)!=addr(td)) { kb.failed=TRUE; return -1; }
    kb.dma->done=0;
    writeReg(STATUS,DONE);
    return (td->flags>>28) || td->buffer ? -1 : 1;
}

static BOOLEAN stage(UINT32 flags,VOID *buf,UINTN size) {
    submit(&kb.dma->control,flags,buf,size);
    writeReg(COMMAND,2);
    for (int i=0;i<1000;i++) {
        int rc=completion();
        if (rc) return rc>0;
        kb.bs->Stall(100);
    }
    kb.failed=TRUE; // Never recycle a descriptor still owned by hardware.
    return FALSE;
}

static BOOLEAN request(UINT16 typeRequest,UINT16 value,UINT16 index,UINT16 length) {
    Dma *d=kb.dma;
    d->setup[0]=typeRequest;
    d->setup[1]=value;
    d->setup[2]=index;
    d->setup[3]=length;
    return stage(DATA0,d->setup,8) &&
           (!length || stage(DATA1|IN_PID,d->config,length)) &&
           stage(DATA1|(length?OUT_PID:IN_PID),NULL,0);
}

static BOOLEAN keyboard(UINTN port,UINT32 lowSpeed) {
    Dma *d=kb.dma;
    UINT8 *b=d->config;
    d->control.flags=lowSpeed|(8<<16);
    d->control.head=d->control.tail=addr(&d->td[kb.index]);
    if (!request(0x0680,0x100,0,8) || b[1]!=1 ||
        (b[7]!=8 && b[7]!=16 && b[7]!=32 && b[7]!=64)) return FALSE;
    d->control.flags=lowSpeed|(b[7]<<16);
    if (!request(0x0500,1,0,0)) return FALSE;
    kb.bs->Stall(3000);
    d->control.flags|=1;
    if (!request(0x0680,0x200,0,9) || b[0]!=9 || b[1]!=2) return FALSE;
    UINTN length=b[2]|(b[3]<<8);
    if (length<9 || length>sizeof d->config || !request(0x0680,0x200,0,length)) return FALSE;
    int iface=-1;
    for (UINTN pos=0;pos+2<=length;) {
        UINT8 *p=b+pos;
        if (p[0]<2 || p[0]>length-pos) return FALSE;
        if (p[1]==4) {
            iface=p[0]>=9 && !p[3] && p[5]==3 && p[6]==1 && p[7]==1 ? p[2] : -1;
        } else if (iface>=0 && p[1]==5 && p[0]>=7 && (p[2]&0xf0)==0x80 &&
                   (p[2]&15) && (p[3]&3)==3 && !p[5] && p[4]>=8 && p[4]<=64 && p[6]) {
            if (!request(0x0900,b[5],0,0) || !request(0x0b21,0,iface,0)) return FALSE;
            d->input.flags=1|lowSpeed|((p[2]&15)<<7)|(p[4]<<16);
            d->input.head=d->input.tail=addr(&d->td[kb.index]);
            submit(&d->input,IN_PID|ROUND,d->report,8);
            unsigned stride=1;
            while (stride<32 && stride*2<=p[6]) stride*=2;
            for (unsigned i=0;i<32;i+=stride) d->periodic[i]=addr(&d->input);
            kb.port=port;
            writeReg(CONTROL,OPERATIONAL|PERIODIC);
            return !kb.failed;
        }
        pos+=p[0];
    }
    return FALSE;
}

static BOOLEAN start(void) {
    EFI_PCI_IO_PROTOCOL *pci=kb.pci;
    if (EFI_ERROR(pci->Attributes(pci,EfiPciIoAttributeOperationGet,0,&kb.attributes)) ||
        EFI_ERROR(pci->Attributes(pci,EfiPciIoAttributeOperationEnable,
                                  EFI_PCI_IO_ATTRIBUTE_MEMORY,NULL))) return FALSE;
    kb.enabled=TRUE;
    // Leave SMM-routed and already operational controllers to firmware.
    if ((readReg(0)&255)!=0x10 || (readReg(CONTROL)&0x1c0)) return FALSE;
    UINT32 hub=readReg(HUB_A);
    UINTN ports=hub&255;
    if (kb.failed || !ports || ports>15) return FALSE;
    UINTN bytes=4096;
    if (EFI_ERROR(pci->AllocateBuffer(pci,AllocateAnyPages,EfiBootServicesData,1,(VOID **)&kb.dma,0)))
        return FALSE;
    if (EFI_ERROR(pci->Map(pci,EfiPciIoOperationBusMasterCommonBuffer,kb.dma,&bytes,&kb.bus,&kb.mapping)))
        return FALSE;
    kb.mapped=TRUE;
    if (bytes<4096 || (kb.bus&4095) || kb.bus>0xfffff000ULL) return FALSE;
    kb.bs->SetMem(kb.dma,4096,0);
    writeReg(DISABLE,0xffffffff);
    writeReg(CONTROL,0);
    kb.bs->Stall(10000);
    writeReg(COMMAND,1);
    kb.bs->Stall(1000);
    if (kb.failed || (readReg(COMMAND)&1)) return FALSE;
    kb.started=TRUE;
    writeReg(HCCA,addr(kb.dma));
    writeReg(CONTROL_HEAD,addr(&kb.dma->control));
    writeReg(INTERVAL,((readReg(INTERVAL)^0x80000000)&0x80000000)|(((11999-210)*6/7)<<16)|11999);
    writeReg(PERIODIC_START,11999*9/10);
    writeReg(STATUS,0xffffffff);
    if (kb.failed || EFI_ERROR(pci->Attributes(pci,EfiPciIoAttributeOperationEnable,
                                              EFI_PCI_IO_ATTRIBUTE_BUS_MASTER,NULL))) return FALSE;
    writeReg(CONTROL,OPERATIONAL|CONTROL_LIST);
    writeReg(HUB_STATUS,1<<16);
    for (UINTN i=0;i<ports;i++) writeReg(PORT+4*i,256);
    kb.bs->Stall(100000+2000*(hub>>24));
    for (UINTN port=PORT;port<PORT+4*ports && !kb.failed;port+=4) {
        if (!(readReg(port)&1)) continue;
        writeReg(port,16);
        for (int n=0;n<100 && (readReg(port)&16);n++) kb.bs->Stall(1000);
        kb.bs->Stall(10000);
        UINT32 state=readReg(port);
        if ((state&19)==3 && keyboard(port,(state&512)?1<<13:0)) return TRUE;
        writeReg(port,1); // Disable this port before reusing address 1.
    }
    return FALSE;
}

void OhciKeyboardClose(void) {
    EFI_PCI_IO_PROTOCOL *pci=kb.pci;
    if (!pci) return;
    if (kb.started) {
        writeReg(CONTROL,0);
        kb.bs->Stall(10000);
        writeReg(COMMAND,1);
        kb.bs->Stall(1000);
        pci->Attributes(pci,EfiPciIoAttributeOperationDisable,EFI_PCI_IO_ATTRIBUTE_BUS_MASTER,NULL);
        writeReg(CONTROL_HEAD,0);
        writeReg(HCCA,0);
        pci->Flush(pci);
    }
    if (kb.mapped) pci->Unmap(pci,kb.mapping);
    if (kb.dma) pci->FreeBuffer(pci,1,kb.dma);
    if (kb.enabled) pci->Attributes(pci,EfiPciIoAttributeOperationSet,kb.attributes,NULL);
    kb.bs->CloseProtocol(kb.handle,&pciGuid,kb.image,kb.handle);
    kb.pci=NULL;
}

BOOLEAN OhciKeyboardOpen(EFI_BOOT_SERVICES *bs,EFI_HANDLE image) {
    EFI_HANDLE *handles;
    UINTN count;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol,&pciGuid,NULL,&count,&handles))) return FALSE;
    for (UINTN i=0;i<count;i++) {
        EFI_PCI_IO_PROTOCOL *pci;
        UINT32 classCode;
        if (EFI_ERROR(bs->HandleProtocol(handles[i],&pciGuid,(VOID **)&pci)) ||
            EFI_ERROR(pci->Pci.Read(pci,EfiPciIoWidthUint32,8,1,&classCode)) ||
            (classCode>>8)!=0x0c0310) continue;
        // BY_DRIVER fails if a firmware driver already owns this device.
        if (EFI_ERROR(bs->OpenProtocol(handles[i],&pciGuid,(VOID **)&pci,image,handles[i],
                                       EFI_OPEN_PROTOCOL_BY_DRIVER))) continue;
        bs->SetMem(&kb,sizeof kb,0);
        kb.bs=bs;
        kb.pci=pci;
        kb.image=image;
        kb.handle=handles[i];
        if (start()) break;
        OhciKeyboardClose();
    }
    bs->FreePool(handles);
    return kb.pci!=NULL;
}

BOOLEAN OhciKeyboardRead(EFI_INPUT_KEY *key) {
    if (!kb.pci || kb.failed) return FALSE;
    int rc=completion();
    if (!rc) return FALSE;
    if (rc<0 || !(readReg(kb.port)&2)) { kb.failed=TRUE; return FALSE; }
    UINT8 *report=kb.dma->report;
    UINT8 usage=0;
    for (int i=2;i<8 && !usage;i++) {
        if (report[i]<4) continue;
        usage=report[i];
        for (int j=2;j<8;j++) if (usage==kb.previous[j]) usage=0;
    }
    kb.bs->CopyMem(kb.previous,report,8);
    submit(&kb.dma->input,IN_PID|ROUND,report,8);
    key->ScanCode=key->UnicodeChar=0;
    if (usage==0x52) key->ScanCode=SCAN_UP;
    else if (usage==0x51) key->ScanCode=SCAN_DOWN;
    else if (usage==0x28 || usage==0x58) key->UnicodeChar='\r';
    else if (usage>=0x1e && usage<=0x26) key->UnicodeChar='1'+usage-0x1e;
    else if (usage>=0x59 && usage<=0x61) key->UnicodeChar='1'+usage-0x59;
    else return FALSE;
    return TRUE;
}
