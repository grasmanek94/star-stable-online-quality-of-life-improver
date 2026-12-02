#include "sso_proxy/proxy_internal.h"
#include <stddef.h>
#include <string.h>
#include <limits.h>
#include <tlhelp32.h>
#include "classifier.inc"
#include "layout_specs.inc"

typedef struct {
    const char *name;
    const BYTE *pattern,*mask;
    SIZE_T length,offset;
    DWORD referenceTargetRva;
    void *wrapper;
    BOOL entry;
    unsigned targetGroup;
} HookSpec;
#include "hook_specs.inc"
void *g_originals[HOOK_COUNT];
void *g_patchSites[HOOK_COUNT];
void *g_particleChildren;
const char *g_categoryNames[14]={"other player horses","other player characters","other player pets",
    "NPC pets / ambient animals (name based)","NPC actors / unclassified NPC models","NPC horses (name based)",
    "standalone riderless horses","sale / display horses","coins / collectible visuals","quest ? / ! markers","NPC floating text / speech bubbles",
    "allowlisted ambient particles","ALL particle visuals (broad)","detail grass"};
typedef struct {
    BYTE *window,*call,*thunk,*nativeTarget;
    BYTE original[256],patched[256];
    SIZE_T length,offset;
} Hook;
static Hook g_hooks[HOOK_COUNT];
static BYTE *g_image,*g_thunks;
static BOOL g_ready,g_installed;
static volatile LONG g_faults;
static DWORD g_epoch;
#ifdef SSO_PROXY_TESTING
static LONG g_testFailAfterWrite=-1;
#endif
_Static_assert(sizeof(Config)==368,"Config layout drift");
_Static_assert(offsetof(Config,hits)==256,"Counter layout drift");

int ProxyHideActor(U64 actor) {
    __try {return SSO5_actor(actor);}
    __except(EXCEPTION_EXECUTE_HANDLER){InterlockedIncrement(&g_faults);return 0;}
}
int ProxyHideVisual(U64 actor) {
    __try {return SSO5_visual(actor);}
    __except(EXCEPTION_EXECUTE_HANDLER){InterlockedIncrement(&g_faults);return 0;}
}
int ProxyHideFlag(U32 index) {
    __try {return SSO5_flag(index);}
    __except(EXCEPTION_EXECUTE_HANDLER){InterlockedIncrement(&g_faults);return 0;}
}
int ProxyHideParticles(U64 actor) {
    __try {return SSO5_particles(actor);}
    __except(EXCEPTION_EXECUTE_HANDLER){InterlockedIncrement(&g_faults);return 0;}
}
LONG VisibilityFaultCount(void){return InterlockedCompareExchange(&g_faults,0,0);}
void VisibilityInitialize(void){for(unsigned i=0;i<CATEGORY_COUNT;i++)g_config.hide[i]=i<11?1:0;}
void VisibilityToggleCategory(unsigned index){
    if(index>=CATEGORY_COUNT)return;
    g_config.hide[index]=g_config.hide[index]==1?0:1;
    ProxyLog("category %u: %s; hide=%u%s",index+1,g_categoryNames[index],g_config.hide[index],g_config.active?" (active)":" (saved for F5)");
}
BOOL VisibilityApplyOptions(const BYTE flags[14],BOOL protectGameplay){
    if(g_ready&&g_epoch>=65535){ProxyLog("Preset refused: cache epoch exhausted; restart game.");return FALSE;}
    BYTE wasActive=g_config.active;g_config.active=0;
    for(unsigned i=0;i<CATEGORY_COUNT;i++)g_config.hide[i]=flags[i]?1:0;
    g_config.protectGameplay=protectGameplay?1:0;
    if(g_ready)g_config.epoch=++g_epoch;
    MemoryBarrier();g_config.active=wasActive;return TRUE;
}
static BOOL Equal(const BYTE *a,const BYTE *b,SIZE_T n){
    for(SIZE_T i=0;i<n;i++)if(((const volatile BYTE*)a)[i]!=b[i])return FALSE;return TRUE;
}
static BOOL ImageHeaders(BYTE *base,IMAGE_NT_HEADERS64 **out){
    IMAGE_DOS_HEADER *dos=(IMAGE_DOS_HEADER*)base;
    if(!base||dos->e_magic!=IMAGE_DOS_SIGNATURE||dos->e_lfanew<0x40||dos->e_lfanew>0x1000)return FALSE;
    IMAGE_NT_HEADERS64 *nt=(IMAGE_NT_HEADERS64*)(base+dos->e_lfanew);
    if(nt->Signature!=IMAGE_NT_SIGNATURE||nt->FileHeader.Machine!=IMAGE_FILE_MACHINE_AMD64||nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC)return FALSE;
    if(nt->FileHeader.NumberOfSections<1||nt->FileHeader.NumberOfSections>96||nt->FileHeader.SizeOfOptionalHeader<sizeof(IMAGE_OPTIONAL_HEADER64))return FALSE;
    SIZE_T headersEnd=(SIZE_T)dos->e_lfanew+24+nt->FileHeader.SizeOfOptionalHeader+(SIZE_T)nt->FileHeader.NumberOfSections*sizeof(IMAGE_SECTION_HEADER);
    if(nt->OptionalHeader.SizeOfHeaders<headersEnd||nt->OptionalHeader.SizeOfImage<nt->OptionalHeader.SizeOfHeaders)return FALSE;
    *out=nt;return TRUE;
}
static BOOL SectionRange(IMAGE_NT_HEADERS64 *nt,DWORD rva,SIZE_T length,DWORD required,DWORD forbidden){
    if((U64)rva+length>nt->OptionalHeader.SizeOfImage)return FALSE;
    IMAGE_SECTION_HEADER *sections=IMAGE_FIRST_SECTION(nt);
    for(unsigned i=0;i<nt->FileHeader.NumberOfSections;i++){
        DWORD size=sections[i].Misc.VirtualSize>sections[i].SizeOfRawData?sections[i].Misc.VirtualSize:sections[i].SizeOfRawData;
        DWORD flags=sections[i].Characteristics;
        if((flags&required)==required&&!(flags&forbidden)&&rva>=sections[i].VirtualAddress&&(U64)rva+length<=(U64)sections[i].VirtualAddress+size)return TRUE;
    }
    return FALSE;
}
static BOOL PointerRange(BYTE *base,IMAGE_NT_HEADERS64 *nt,const void *pointer,SIZE_T length,DWORD required,DWORD forbidden){
    UINT_PTR at=(UINT_PTR)pointer,start=(UINT_PTR)base;
    return at>=start&&(U64)(at-start)+length<=nt->OptionalHeader.SizeOfImage&&SectionRange(nt,(DWORD)(at-start),length,required,forbidden);
}
static BOOL PatternMatches(const BYTE *bytes,const BYTE *pattern,const BYTE *mask,SIZE_T length){
    for(SIZE_T i=0;i<length;i++)if(mask[i]&&bytes[i]!=pattern[i])return FALSE;
    return TRUE;
}
static BYTE *RelativeTarget(const BYTE *instruction){INT32 displacement;memcpy(&displacement,instruction+1,4);return (BYTE*)((INT64)(UINT_PTR)instruction+5+displacement);}
static BYTE *HookTarget(const HookSpec *spec,BYTE *window){
    BYTE *call=window+spec->offset;
    if(spec->entry){
        static const BYTE stolen[5]={0x48,0x89,0x5C,0x24,0x08};
        BYTE *tail=window+spec->length-5;
        if(!Equal(call,stolen,sizeof(stolen))||tail[0]!=0xE9)return NULL;
        return RelativeTarget(tail);
    }
    return call[0]==0xE8?RelativeTarget(call):NULL;
}
static BOOL FindUnique(BYTE *base,IMAGE_NT_HEADERS64 *nt,const HookSpec *spec,Hook *hook){
    if(spec->length>sizeof(hook->original)||spec->length<5||spec->offset>spec->length-5||
       (spec->entry&&spec->length<10)||spec->targetGroup>=TARGET_GROUP_COUNT)return FALSE;
    const TargetGroup *group=&g_targetGroups[spec->targetGroup];
    IMAGE_SECTION_HEADER *sections=IMAGE_FIRST_SECTION(nt);
    BOOL matchedBytes=FALSE;
    for(unsigned s=0;s<nt->FileHeader.NumberOfSections;s++){
        IMAGE_SECTION_HEADER *section=&sections[s];
        if(!(section->Characteristics&IMAGE_SCN_MEM_EXECUTE))continue;
        SIZE_T size=section->Misc.VirtualSize>section->SizeOfRawData?section->Misc.VirtualSize:section->SizeOfRawData;
        if((U64)section->VirtualAddress+size>nt->OptionalHeader.SizeOfImage)return FALSE;
        BYTE *start=base+section->VirtualAddress;
        for(SIZE_T at=0;at+spec->length<=size;at++){
            if(spec->mask[0]&&start[at]!=spec->pattern[0])continue;
            BYTE *window=start+at;
            if(!PatternMatches(window,spec->pattern,spec->mask,spec->length))continue;
            matchedBytes=TRUE;
            BYTE *target=HookTarget(spec,window);
            if(!PointerRange(base,nt,target,group->length,IMAGE_SCN_MEM_EXECUTE,0)||
               !PatternMatches(target,group->pattern,group->mask,group->length))continue;
            if(hook->window){
                ProxyLog("F5 rejected: %s has multiple signature matches with the expected helper.",spec->name);
                return FALSE;
            }
            hook->window=window;
            hook->nativeTarget=target;
        }
    }
    if(!hook->window){
        ProxyLog(matchedBytes?"F5 rejected: %s signature matched, but no destination matches helper %s.":"F5 rejected: %s signature not found (expected helper %s).",
                 spec->name,group->name);
        return FALSE;
    }
    hook->call=hook->window+spec->offset;
    hook->length=spec->length;
    hook->offset=spec->offset;
    memcpy(hook->original,hook->window,hook->length);
    memcpy(hook->patched,hook->original,hook->length);
    return TRUE;
}
static BOOL LocalLayout(U64 registryAddress,U64 localRef,U64 playerVtable,U64 horseVtable){
    U64 registry=Q(registryAddress,0);if(!registry)return FALSE;
    U64 begin=Q(registry,0),end=Q(registry,8);
    if(!begin||end<begin||end-begin>0x10000000||((end-begin)&63))return FALSE;
    U64 count=(end-begin)>>6,player=resolve(begin,count,localRef);
    if(!player||Q(player,0)!=playerVtable||!(B(player,144)&4))return FALSE;
    U64 horse=resolve(begin,count,player+1608);
    return horse&&Q(horse,0)==horseVtable&&(B(horse,144)&4)&&resolve(begin,count,horse+152)==player;
}
/* Resolve exact primary RTTI identities instead of trusting vtable RVAs. */
static BOOL ResolveVtables(BYTE *base,IMAGE_NT_HEADERS64 *nt,U64 found[RTTI_CLASS_COUNT]){
    IMAGE_SECTION_HEADER *sections=IMAGE_FIRST_SECTION(nt);ZeroMemory(found,RTTI_CLASS_COUNT*sizeof(*found));
    for(unsigned s=0;s<nt->FileHeader.NumberOfSections;s++){
        IMAGE_SECTION_HEADER *section=&sections[s];DWORD flags=section->Characteristics;
        if(!(flags&IMAGE_SCN_MEM_READ)||(flags&(IMAGE_SCN_MEM_EXECUTE|IMAGE_SCN_MEM_WRITE)))continue;
        SIZE_T size=section->Misc.VirtualSize>section->SizeOfRawData?section->Misc.VirtualSize:section->SizeOfRawData;
        if((U64)section->VirtualAddress+size>nt->OptionalHeader.SizeOfImage)return FALSE;
        for(SIZE_T at=0;at+16<=size;at+=8){
            BYTE *slot=base+section->VirtualAddress+at,*col=(BYTE*)(UINT_PTR)Q((U64)slot,0);
            if(!PointerRange(base,nt,col,24,IMAGE_SCN_MEM_READ,IMAGE_SCN_MEM_EXECUTE))continue;
            if(D((U64)col,0)!=1||D((U64)col,4)!=0||D((U64)col,8)!=0||D((U64)col,20)!=(DWORD)(col-base))continue;
            DWORD typeRva=D((U64)col,12);if((U64)typeRva+16>=nt->OptionalHeader.SizeOfImage)continue;
            BYTE *name=base+typeRva+16,*vtable=slot+8;
            for(unsigned i=0;i<RTTI_CLASS_COUNT;i++){
                SIZE_T length=strlen(g_rttiNames[i])+1;
                if(!PointerRange(base,nt,name,length,IMAGE_SCN_MEM_READ,IMAGE_SCN_MEM_EXECUTE)||memcmp(name,g_rttiNames[i],length))continue;
                if(!PointerRange(base,nt,vtable,15*8,IMAGE_SCN_MEM_READ,IMAGE_SCN_MEM_EXECUTE))return FALSE;
                U64 first=Q((U64)vtable,0),update=Q((U64)vtable,14*8);
                if(!PointerRange(base,nt,(void*)(UINT_PTR)first,1,IMAGE_SCN_MEM_EXECUTE,0)||!PointerRange(base,nt,(void*)(UINT_PTR)update,1,IMAGE_SCN_MEM_EXECUTE,0))return FALSE;
                if(found[i]&&found[i]!=(U64)vtable){ProxyLog("F5 rejected: ambiguous RTTI identity %s.",g_rttiNames[i]);return FALSE;}
                found[i]=(U64)vtable;
            }
        }
    }
    for(unsigned i=0;i<RTTI_CLASS_COUNT;i++)if(!found[i]){ProxyLog("F5 rejected: RTTI identity missing: %s.",g_rttiNames[i]);return FALSE;}
    return TRUE;
}
static BOOL ResolveTargetsAndBindings(BYTE *base,IMAGE_NT_HEADERS64 *nt,Hook hooks[HOOK_COUNT],U64 bindings[2]){
    BYTE *targets[TARGET_GROUP_COUNT]={0},*resolver=NULL;
    for(unsigned i=0;i<HOOK_COUNT;i++){
        unsigned group=g_specs[i].targetGroup;
        if(group>=TARGET_GROUP_COUNT)return FALSE;
        if(targets[group]&&targets[group]!=hooks[i].nativeTarget){ProxyLog("F5 rejected: helper relationship differs for %s.",g_targetGroups[group].name);return FALSE;}
        targets[group]=hooks[i].nativeTarget;
    }
    for(unsigned i=0;i<TARGET_GROUP_COUNT;i++){
        const TargetGroup *group=&g_targetGroups[i];
        if(!targets[i]||!PointerRange(base,nt,targets[i],group->length,IMAGE_SCN_MEM_EXECUTE,0)||!PatternMatches(targets[i],group->pattern,group->mask,group->length)){
            ProxyLog("F5 rejected: helper body does not validate: %s.",group->name);return FALSE;
        }
    }
    for(unsigned i=0;i<2;i++){
        const BindingSpec *spec=&g_bindings[i];BYTE *source=targets[spec->sourceGroup];
        if(spec->sourceCallOffset>=0){
            BYTE *call=source+spec->sourceCallOffset;
            if(!PointerRange(base,nt,call,5,IMAGE_SCN_MEM_EXECUTE,0)||call[0]!=0xE8)return FALSE;
            source=RelativeTarget(call);if(i==0)resolver=source;
        }
        if(!PointerRange(base,nt,source,spec->length,IMAGE_SCN_MEM_EXECUTE,0)||!PatternMatches(source,spec->pattern,spec->mask,spec->length)){
            ProxyLog("F5 rejected: binding code differs: %s.",spec->name);return FALSE;
        }
        INT32 displacement;memcpy(&displacement,source+spec->displacementOffset,4);
        BYTE *address=(BYTE*)((INT64)(UINT_PTR)source+spec->instructionEnd+displacement);
        if(!PointerRange(base,nt,address,spec->span,IMAGE_SCN_MEM_READ|IMAGE_SCN_MEM_WRITE,IMAGE_SCN_MEM_EXECUTE))return FALSE;
        bindings[i]=(U64)address;
    }
    /* The getter's near JNZ reaches the record resolver. Keep its stride,
       generation/index and object offsets checked even when addresses move. */
    INT32 recordDisplacement;memcpy(&recordDisplacement,resolver+15,4);
    BYTE *records=(BYTE*)((INT64)(UINT_PTR)resolver+19+recordDisplacement);
    if(!PointerRange(base,nt,records,sizeof(registry_records_pattern),IMAGE_SCN_MEM_EXECUTE,0)||
       !PatternMatches(records,registry_records_pattern,registry_records_mask,sizeof(registry_records_pattern))){
        ProxyLog("F5 rejected: registry record structure code differs.");return FALSE;
    }
    for(unsigned i=0;i<TARGET_GROUP_COUNT;i++)for(SIZE_T j=0;j<g_targetGroups[i].relationCount;j++){
        const TargetRelation *relation=&g_targetGroups[i].relations[j];BYTE *instruction=targets[i]+relation->offset;
        BYTE *expected=relation->targetGroup<0?resolver:targets[relation->targetGroup];
        if(!PointerRange(base,nt,instruction,5,IMAGE_SCN_MEM_EXECUTE,0)||instruction[0]!=relation->opcode||RelativeTarget(instruction)!=expected){
            ProxyLog("F5 rejected: helper call/tail relationship differs: %s.",g_targetGroups[i].name);return FALSE;
        }
    }
    return TRUE;
}
static BYTE *AllocateNear(BYTE *base,SIZE_T size){
    SYSTEM_INFO si;GetSystemInfo(&si);UINT_PTR gran=si.dwAllocationGranularity;
    UINT_PTR center=(UINT_PTR)base&~(gran-1);
    for(UINT_PTR distance=gran;distance<0x70000000;distance+=gran){
        UINT_PTR candidates[2]={center+distance,center>distance?center-distance:0};
        for(unsigned i=0;i<2;i++){
            if(candidates[i]<(UINT_PTR)si.lpMinimumApplicationAddress||candidates[i]>(UINT_PTR)si.lpMaximumApplicationAddress-size)continue;
            MEMORY_BASIC_INFORMATION mbi;
            if(VirtualQuery((void*)candidates[i],&mbi,sizeof(mbi))&&mbi.State==MEM_FREE&&mbi.RegionSize>=size){
                BYTE *p=VirtualAlloc((void*)candidates[i],size,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
                if(p)return p;
            }
        }
    }
    return NULL;
}
static BOOL Discover(BYTE *base,IMAGE_NT_HEADERS64 *nt,Hook temporary[HOOK_COUNT],U64 bindings[2],U64 vtables[RTTI_CLASS_COUNT]){
    ZeroMemory(temporary,HOOK_COUNT*sizeof(*temporary));
    for(unsigned i=0;i<HOOK_COUNT;i++){
        if(!FindUnique(base,nt,&g_specs[i],&temporary[i]))return FALSE;
    }
    return ResolveTargetsAndBindings(base,nt,temporary,bindings)&&ResolveVtables(base,nt,vtables);
}
static BOOL Prepare(BYTE *base){
    IMAGE_NT_HEADERS64 *nt;
    if(!ImageHeaders(base,&nt)){ProxyLog("F5 rejected: invalid Windows x64 PE headers. OpenGL forwarding continues.");return FALSE;}
    if(g_ready){
        BOOL valid=base==g_image&&LocalLayout(g_config.registryAddress,g_config.localRefAddress,g_config.playerSSO,g_config.horse);
        if(!valid)ProxyLog("F5 rejected: prepared image/local ownership no longer validates. Enter the world and retry.");
        return valid;
    }
    Hook temporary[HOOK_COUNT];U64 bindings[2],vtables[RTTI_CLASS_COUNT];
    if(!Discover(base,nt,temporary,bindings,vtables))return FALSE;
    if(!LocalLayout(bindings[0],bindings[1],vtables[SSO_VT_PLAYERSSO],vtables[SSO_VT_HORSE])){
        ProxyLog("F5 rejected: local player/horse not ready or ownership/registry structure differs. Enter the world and retry.");return FALSE;
    }
    U64 registry=Q(bindings[0],0),count=(Q(registry,8)-Q(registry,0))>>6;
    U32 capacity=0x100000;while(capacity<count&&capacity<0x400000)capacity*=2;
    if(capacity<count){ProxyLog("F5 rejected: actor registry exceeds bounded capacity.");return FALSE;}
    Cache *cache=VirtualAlloc(NULL,(SIZE_T)capacity*sizeof(Cache),MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    BYTE *thunks=AllocateNear(base,65536);
    if(!cache||!thunks){if(cache)VirtualFree(cache,0,MEM_RELEASE);if(thunks)VirtualFree(thunks,0,MEM_RELEASE);ProxyLog("F5 rejected: allocation failed; no game code changed.");return FALSE;}
    for(unsigned i=0;i<HOOK_COUNT;i++){
        BYTE *thunk=thunks+i*16;thunk[0]=0xFF;thunk[1]=0x25;
        U64 wrapper=(U64)g_specs[i].wrapper;memcpy(thunk+6,&wrapper,8);thunk[14]=thunk[15]=0x90;
        INT64 displacement=thunk-(temporary[i].call+5);
        if(displacement<INT32_MIN||displacement>INT32_MAX){VirtualFree(cache,0,MEM_RELEASE);VirtualFree(thunks,0,MEM_RELEASE);ProxyLog("F5 rejected: near CALL range validation failed.");return FALSE;}
        INT32 rel=(INT32)displacement;temporary[i].thunk=thunk;
        temporary[i].patched[temporary[i].offset]=g_specs[i].entry?0xE9:0xE8;memcpy(temporary[i].patched+temporary[i].offset+1,&rel,4);
    }
    DWORD old;
    if(!VirtualProtect(thunks,65536,PAGE_EXECUTE_READ,&old)){VirtualFree(cache,0,MEM_RELEASE);VirtualFree(thunks,0,MEM_RELEASE);ProxyLog("F5 rejected: cannot protect prepared code block.");return FALSE;}
    FlushInstructionCache(GetCurrentProcess(),thunks,65536);
    memcpy(g_hooks,temporary,sizeof(g_hooks));g_image=base;g_thunks=thunks;
    for(unsigned i=0;i<HOOK_COUNT;i++){
        g_patchSites[i]=g_hooks[i].call;
        g_originals[i]=g_specs[i].entry?g_hooks[i].call+5:g_hooks[i].nativeTarget;
        if(g_specs[i].entry)g_particleChildren=g_hooks[i].nativeTarget;
    }
    g_config.base=(U64)base;g_config.registryAddress=bindings[0];g_config.localRefAddress=bindings[1];
    g_config.cacheAddress=(U64)cache;g_config.capacity=capacity;
    U64 *dest=&g_config.mesh;for(unsigned i=0;i<RTTI_CLASS_COUNT;i++)dest[i]=vtables[i];
    g_ready=TRUE;ProxyLog("prepared %u unique hooks; cache=%u records (%u MiB). No code sites changed yet.",HOOK_COUNT,capacity,(unsigned)(capacity*sizeof(Cache)/(1024*1024)));
    return TRUE;
}

typedef struct {HANDLE handles[512];BYTE suspended[512];unsigned count;} ThreadSet;
static void ResumeClose(ThreadSet *set){
    for(unsigned i=0;i<set->count;i++){if(set->suspended[i])ResumeThread(set->handles[i]);CloseHandle(set->handles[i]);}
    set->count=0;
}
static BOOL OpenOtherThreads(ThreadSet *set){
    ZeroMemory(set,sizeof(*set));DWORD process=GetCurrentProcessId(),self=GetCurrentThreadId();
    HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if(snapshot==INVALID_HANDLE_VALUE)return FALSE;
    THREADENTRY32 entry;entry.dwSize=sizeof(entry);BOOL ok=Thread32First(snapshot,&entry),good=ok;
    while(ok){
        if(entry.th32OwnerProcessID==process&&entry.th32ThreadID!=self){
            if(set->count>=512){good=FALSE;break;}
            HANDLE h=OpenThread(THREAD_SUSPEND_RESUME|THREAD_GET_CONTEXT|THREAD_QUERY_INFORMATION,FALSE,entry.th32ThreadID);
            if(!h){if(GetLastError()!=ERROR_INVALID_PARAMETER){good=FALSE;break;}}
            else set->handles[set->count++]=h;
        }
        ok=Thread32Next(snapshot,&entry);
    }
    if(!ok&&GetLastError()!=ERROR_NO_MORE_FILES)good=FALSE;
    CloseHandle(snapshot);if(!good)ResumeClose(set);return good;
}
static BOOL Pause(ThreadSet *set){
    for(unsigned i=0;i<set->count;i++){
        if(SuspendThread(set->handles[i])==(DWORD)-1){DWORD exitCode=STILL_ACTIVE;if(GetExitCodeThread(set->handles[i],&exitCode)&&exitCode!=STILL_ACTIVE)continue;return FALSE;}
        set->suspended[i]=1;
    }
    return TRUE;
}
static BOOL BusyInstruction(ThreadSet *set,BOOL *readable){
    *readable=TRUE;
    for(unsigned t=0;t<set->count;t++)if(set->suspended[t]){
        CONTEXT context;context.ContextFlags=CONTEXT_CONTROL;
        if(!GetThreadContext(set->handles[t],&context)){DWORD exitCode=STILL_ACTIVE;if(GetExitCodeThread(set->handles[t],&exitCode)&&exitCode!=STILL_ACTIVE)continue;*readable=FALSE;return FALSE;}
        for(unsigned i=0;i<HOOK_COUNT;i++)if(context.Rip>=(U64)g_hooks[i].call&&context.Rip<(U64)g_hooks[i].call+5)return TRUE;
    }
    return FALSE;
}
/* No allocation, CRT, file IO or logging below while other threads are paused.
   Code caves/DLL remain mapped even if a suspended thread is inside a wrapper. */
static BOOL ChangeSites(BOOL enable){
    SYSTEM_INFO system;GetSystemInfo(&system);SIZE_T pageSize=system.dwPageSize;
    BYTE *pages[HOOK_COUNT];DWORD protections[HOOK_COUNT];unsigned pageCount=0;
    for(unsigned i=0;i<HOOK_COUNT;i++){
        if(((UINT_PTR)g_hooks[i].call&(pageSize-1))+5>pageSize)return FALSE;
        BYTE *page=(BYTE*)((UINT_PTR)g_hooks[i].call&~(pageSize-1));unsigned j;
        for(j=0;j<pageCount;j++)if(pages[j]==page)break;
        if(j==pageCount)pages[pageCount++]=page;
    }
    for(unsigned attempt=0;attempt<16;attempt++){
        ThreadSet threads;if(!OpenOtherThreads(&threads))return FALSE;
        BOOL good=FALSE,busy=FALSE,readable=FALSE;unsigned changedProtections=0;
        __try {
            if(!Pause(&threads))__leave;
            busy=BusyInstruction(&threads,&readable);if(busy||!readable)__leave;
            for(unsigned i=0;i<HOOK_COUNT;i++){
                Hook *h=&g_hooks[i];
                if(enable){if(!Equal(h->window,h->original,h->length))__leave;}
                else if(!Equal(h->window,h->original,h->length)&&!Equal(h->window,h->patched,h->length))__leave;
            }
            /* __leave above exits only a loop's enclosing try, never writes. */
            for(unsigned i=0;i<pageCount;i++){
                if(!VirtualProtect(pages[i],pageSize,PAGE_EXECUTE_READWRITE,&protections[i]))__leave;
                changedProtections++;
            }
            for(unsigned i=0;i<HOOK_COUNT;i++){
                Hook *h=&g_hooks[i];const BYTE *data=(enable?h->patched:h->original)+h->offset;
                for(unsigned j=0;j<5;j++)((volatile BYTE*)h->call)[j]=data[j];
#ifdef SSO_PROXY_TESTING
                if(enable&&g_testFailAfterWrite==(LONG)i){g_testFailAfterWrite=-1;RaiseException(0xE0005510,0,0,NULL);}
#endif
            }
            good=TRUE;
            for(unsigned i=0;i<HOOK_COUNT;i++)if(!Equal(g_hooks[i].window,enable?g_hooks[i].patched:g_hooks[i].original,g_hooks[i].length))good=FALSE;
            if(!good&&enable){
                for(unsigned i=0;i<HOOK_COUNT;i++)for(unsigned j=0;j<5;j++)((volatile BYTE*)g_hooks[i].call)[j]=g_hooks[i].original[g_hooks[i].offset+j];
            }
            FlushInstructionCache(GetCurrentProcess(),NULL,0);
        } __finally {
            for(unsigned i=0;i<changedProtections;i++){DWORD ignored;VirtualProtect(pages[i],pageSize,protections[i],&ignored);}
            ResumeClose(&threads);
        }
        if(good)return TRUE;
        if(!busy)return FALSE;
        Sleep(2);
    }
    return FALSE;
}
BOOL VisibilityEnable(HMODULE module){
    if(g_installed){ProxyLog(g_config.active?"F5: hiding already enabled.":"F5 refused: a previous restore still needs recovery. Press F6 after removing the conflicting modifier.");return g_config.active!=0;}
    BOOL ready=FALSE;
    __try {ready=Prepare((BYTE*)module);}
    __except(EXCEPTION_EXECUTE_HANDLER){ProxyLog("F5 rejected: unreadable module/actor layout; no activation.");return FALSE;}
    if(!ready)return FALSE;
    if(g_epoch>=65535){ProxyLog("F5 rejected: cache epoch exhausted; restart game.");return FALSE;}
    g_config.active=0;g_config.epoch=++g_epoch;ZeroMemory((void*)g_config.hits,sizeof(g_config.hits));
    BOOL changed=FALSE;
    __try {changed=ChangeSites(TRUE);}
    __except(EXCEPTION_EXECUTE_HANDLER){changed=FALSE;}
    if(!changed){
        /* Retain recovery state even after an exceptional partial write. */
        __try {for(unsigned i=0;i<HOOK_COUNT;i++)if(!Equal(g_hooks[i].call,g_hooks[i].original+g_hooks[i].offset,5))g_installed=TRUE;}
        __except(EXCEPTION_EXECUTE_HANDLER){g_installed=TRUE;}
        ProxyLog("F5 rejected: code changed, a thread was busy, or patch/protection failed. Hiding remains off; recovery=%s.",g_installed?"F6/restart required":"not needed");return FALSE;
    }
    g_installed=TRUE;g_config.active=1;ProxyLog("F5: hiding ENABLED; all %u call sites verified. Category choices retained.",HOOK_COUNT);return TRUE;
}
BOOL VisibilityDisable(void){
    g_config.active=0;
    if(!g_installed){ProxyLog("F6: already restored; hiding off.");return TRUE;}
    BOOL restored=FALSE;
    __try {restored=ChangeSites(FALSE);}
    __except(EXCEPTION_EXECUTE_HANDLER){restored=FALSE;}
    if(!restored){ProxyLog("F6: switches set to passthrough, but exact byte restoration refused/failed. Do not unload the proxy; remove conflicting patches and retry, or restart game.");return FALSE;}
    g_installed=FALSE;ProxyLog("F6: all original calls RESTORED. Native fade-in may take a few seconds.");return TRUE;
}

#ifdef SSO_PROXY_TESTING
Config *VisibilityTestConfig(void){return &g_config;}
unsigned VisibilityTestHookCount(void){return HOOK_COUNT;}
void *VisibilityTestCall(unsigned i){return i<HOOK_COUNT?g_hooks[i].call:NULL;}
void *VisibilityTestWrapper(unsigned i){return i<HOOK_COUNT?g_specs[i].wrapper:NULL;}
BOOL VisibilityTestInstalled(void){return g_installed;}
void VisibilityTestFailAfterWrite(LONG index){g_testFailAfterWrite=index;}
/* Optional file audit: discovery only, no cache/thunk allocation or patching. */
BOOL VisibilityTestInspect(HMODULE module,void *sites[HOOK_COUNT],void *targets[HOOK_COUNT],U64 bindings[2],U64 vtables[RTTI_CLASS_COUNT]){
    BYTE *base=(BYTE*)module;IMAGE_NT_HEADERS64 *nt;Hook hooks[HOOK_COUNT];
    __try {
        if(!ImageHeaders(base,&nt)||!Discover(base,nt,hooks,bindings,vtables))return FALSE;
        for(unsigned i=0;i<HOOK_COUNT;i++){sites[i]=hooks[i].call;targets[i]=hooks[i].nativeTarget;}
        return TRUE;
    } __except(EXCEPTION_EXECUTE_HANDLER){return FALSE;}
}
#endif
