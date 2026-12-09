// G15Fan: ventoinhas do Dell G15 5530 no macOS pelo metodo ACPI WMAX do dispositivo \_SB.AMWW (PNP0C14, SSDT
// "AWCCTABL"), o mesmo caminho do driver alienware-wmi do Linux (drivers/platform/x86/dell/alienware-wmi-wmax.c).
//
// WMAX(Arg0 = 0, Arg1 = metodo, Arg2 = buffer de 4 bytes {operacao, arg1, arg2, 0}) -> inteiro de 32 bits
//   0x14 informacao: 02 descricao (n fans, n temps, n ?, n perfis), 03 id do recurso [indice], 04 temperatura [sensor],
//        05 rpm [fan], 08 rpm min, 09 rpm max, 0B perfil atual, 0C boost [fan]
//   0x15 controle:   01 ativa perfil [id], 02 boost [fan] [valor]
//   0x25 G-Mode:     01 alterna o "game shift", 02 estado
//   G-Mode completo (como o alienware-wmi com o quirk gmode dos "Dell G15"): game shift ligado + perfil 0xAB, que o
//   firmware nao anuncia na lista. Qualquer outro perfil: game shift desligado + o perfil.
//   0xFFFFFFFF / 0xFFFFFFFE = erro
//
// Interface (registro do macOS, classe G15Fan):
//   leitura:  propriedades "Fans" (ID, RPM, Min, Max, Boost), "Temps" (sensor -> C), "Profile", "Profiles", "GMode",
//             "SleepDebug" (contadores do SSDT de sono carregado: metodo \_SB.AMWW.GSLP)
// Sono (so com o acpi/opt/SSDT-RTXKEXT carregado, que cria \_SB.AMWW.GOFF/GONN). No Deep Idle o macOS nao roda nenhum
//   metodo ACPI de sono, entao o kext chama:
//   - GOFF (PG01._OFF: corta a energia da RTX) quando a ponte PCIe da RTX (IOPCIDevice do PEG1, interessado nela com
//     registerInterestedDriver) termina de ir para o estado 0 no sono: depois do NVRM parar a GPU e do GFX0. O aviso de
//     prioridade do sono chega ~90 s ANTES disso (trace point 0x12; logs/macos/ordem-sono-deepidle.txt), entao ele so
//     marca que o sistema vai dormir.
//   - GONN (PG01._ON: religa) no kIOMessageSystemWillPowerOn do aviso de prioridade, que vem antes do GFX0/NVRM
//     acordarem; e, de reserva, quando o PEG1 vai sair do estado 0.
//   Propriedade "SleepHooks": PEG1 achado, avisos recebidos e chamadas feitas (o IOLog do kext nao aparece no log).
//   Modo bateria (acpi/opt/SSDT-RTXBOOT: \_SB.AMWW.GBOF = 1, config uhd com a RTX escondida): GOFF ao iniciar e
//   nunca GONN (a RTX fica desligada a sessao inteira).
//   escrita:  IORegistryEntrySetCFProperties com {"Refresh": qualquer}, {"FanBoost": 0..100} (todas as ventoinhas),
//             {"Profile": id anunciado pelo firmware ou 0xAB = G-Mode}, {"GMode": bool} (desligar volta ao ultimo perfil). Escrita so do usuario da sessao grafica ou root.
// Tempo da luz do teclado (09/11/2026): chamada SMBIOS da Dell classe 4 / select 11 pelo metodo \_SB.AMW0.WMBA (GUID
//   A80593CE, o mesmo do dell-smbios-wmi do Linux; e o que o "stop_timeout" do dell::kbd_backlight usa). Buffer:
//   u16 classe, u16 select, u32 entrada[4], u32 saida[4], u32 argattrib, u32 blength (0) = 0x2C bytes; o firmware
//   devolve o buffer com a saida. Entrada[0] = 1 le o estado, 2 grava: entrada[1] = modo(bits 0-15) | gatilhos(16-23) |
//   tempo bateria (24-29) | unidade (30-31: 0 s, 1 min, 2 h, 3 dias); entrada[2] = als | nivel<<16 | tempo e unidade
//   na tomada (24-31). Tempo 0 = nunca apaga. Testado no Fedora (stop_timeout 5s apagou a luz em 5 s).
//   escrita: {"KbdTimeout": segundos (0 = nunca)} nos dois (bateria e tomada); leitura: "KbdTimeout" = {Batt, AC} em s.
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#define G15FL_IMPL
#include "g15_filelog.hpp"

#define LOG(fmt, ...) g15fl::logf("G15Fan: " fmt, ##__VA_ARGS__)

class G15Fan : public IOService {
    OSDeclareDefaultStructors(G15Fan)

    IOACPIPlatformDevice *acpi {nullptr};
    IOLock *lock {nullptr};
    static constexpr int MAXRES = 16;
    uint8_t fans[MAXRES] {}, temps[MAXRES] {}, profiles[MAXRES] {};
    int nfans {0}, ntemps {0}, nprofiles {0};
    uint32_t fanMin[MAXRES] {}, fanMax[MAXRES] {};
    static constexpr uint8_t GMODE = 0xAB;
    uint8_t lastProfile {0};                          // ultimo perfil normal, para sair do G-Mode
    IONotifier *sleepNotifier {nullptr};              // sono do macOS (armar o EC; e a RTX com o SSDT-RTXKEXT)
    IONotifier *pciNotifier {nullptr};                // espera o IOPCIDevice do PEG1 aparecer
    IOService *peg1 {nullptr};                        // ponte PCIe da RTX (interessado no estado de energia dela)
    bool systemSleeping {false};                      // entre o aviso de sono e o de acordar
    bool rtxBootOff {false};                          // SSDT-RTXBOOT: RTX desligada desde o boot (modo bateria)
    uint32_t hk[6] {};                                // contadores: avisos sono/acordar, PEG1 ->0 / ->on, GOFF, GONN
    bool hasRtx {false};                              // SSDT-RTXKEXT presente (GOFF/GONN)
    uint32_t wk[4] {};                                // armar o EC: vezes ligado, desligado, ultimo resultado tampa/botao
    bool pepIn {false};                               // avisos de entrada no Modern Standby dados, falta a saida
    bool pepOff {false};                              // boot-arg -g15fan-pep-off
    uint32_t pep[8] {};                               // entradas, saidas, ultimo resultado das funcoes 3, 5, 6, 4
    bool rtxIdle {false};                             // "imitar o repouso": NVRM (e audio) pedidos para o estado 0
    bool rtxIdleCut {false};                          // boot-arg -g15fan-rtxpm-corte: GOFF quando o PEG1 chega a 0
    uint32_t rp[6] {};                                // pedidos ->0, pedidos ->1, PEG1 ->0 fora do sono, GOFF, servicos achados, ultimo modo
    int rtxPm(uint32_t mode);
    void publishRtxPm();
    IOReturn rtd3Power(uint32_t op, uint32_t *msOut);  // G15RtxPower: corte/religada pedidos pelo NVRM (RTD3 do RM)
    bool rtd3Seen {false};                            // o NVRM ja usou o G15RtxPower neste boot (RtxPm fica recusado)
    bool rtd3Cut {false};                             // energia cortada pelo G15RtxPower (audio pedido para 0 por ele)
    uint32_t rt[8] {};                                // cortes, religadas, audio ocupado, falhas GOFF, falhas GONN, ms GOFF, ms GONN, ms espera audio
    void publishRtd3();
    void publishPcieLinks();
    bool pegLdis {false};                             // Link Disable posto no PEG1 (teste #87, so manual)
    IOReturn pegLinkDisable(bool on);
    IOReturn pegAspm(UInt32 mode);
    UInt16 pegAspmOrig[3] {0xFFFF, 0xFFFF, 0xFFFF};   // LNKCTL de antes: PEG1, 1:0:0, 1:0:1
    UInt16 pegLtrOrig {0xFFFF};                         // DEVCTL2 da RTX antes do LTR
    IOReturn dmiDump();
    IOReturn muxQuery();
    IOReturn dsmProbe(UInt32 which);
    IOReturn muxTest(UInt32 secs);
    IOReturn muxSet(UInt32 lado);
    IOReturn muxRoute(UInt32 lado);
public:
    IOReturn igpuPanel(int onPct);   // publico: o diagnostico da troca do boot (muxDiagFn) le
protected:
    IOReturn pmcDump();
    IOReturn pmcLtrIgnore(uint32_t mask);

    static IOReturn sleepWake(void *target, void *ref, UInt32 msg, IOService *prov, void *arg, vm_size_t argSize);
    static bool pciPublished(void *target, void *ref, IOService *dev, IONotifier *n);
    void callRtx(const char *m, int counter);
    void armWake(UInt32 on);
    IOReturn pepDsm(UInt32 fn);
    void pepNotify(bool enter);
    void publishHooks();

    bool gameShift(bool on);
    bool activate(uint8_t p);

    bool wmax(uint8_t method, uint8_t op, uint8_t a1, uint8_t a2, uint32_t *out);
    IOACPIPlatformDevice *amw0 {nullptr};             // \_SB.AMW0 (WMBA = chamadas SMBIOS da Dell)
    bool smbios(uint16_t cls, uint16_t sel, uint32_t in[4], uint32_t out[4]);
    bool kbdTimeoutRead();
    bool kbdTimeoutWrite(uint32_t secs);
    bool enumerate();
    void refresh();

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *props) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags caps, unsigned long state, IOService *who) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags caps, unsigned long state, IOService *who) override;
};

OSDefineMetaClassAndStructors(G15Fan, IOService)

bool G15Fan::wmax(uint8_t method, uint8_t op, uint8_t a1, uint8_t a2, uint32_t *out) {
    uint8_t buf[4] = {op, a1, a2, 0};
    OSNumber *inst = OSNumber::withNumber(0ULL, 32), *mid = OSNumber::withNumber(method, 32);
    OSData *arg = OSData::withBytes(buf, sizeof buf);
    OSObject *params[3] = {inst, mid, arg}, *res = nullptr;
    IOReturn r = (inst && mid && arg) ? acpi->evaluateObject("WMAX", &res, params, 3) : kIOReturnNoMemory;
    OSSafeReleaseNULL(inst); OSSafeReleaseNULL(mid); OSSafeReleaseNULL(arg);
    OSNumber *n = OSDynamicCast(OSNumber, res);
    bool ok = r == kIOReturnSuccess && n;
    uint32_t v = ok ? n->unsigned32BitValue() : 0;
    OSSafeReleaseNULL(res);
    if (!ok || v == 0xFFFFFFFF || v == 0xFFFFFFFE) return false;
    if (out) *out = v;
    return true;
}

bool G15Fan::smbios(uint16_t cls, uint16_t sel, uint32_t in[4], uint32_t out[4]) {
    if (!amw0) return false;
    uint8_t buf[0x2C] {};
    memcpy(buf, &cls, 2); memcpy(buf + 2, &sel, 2); memcpy(buf + 4, in, 16);
    OSNumber *inst = OSNumber::withNumber(0ULL, 32), *mid = OSNumber::withNumber(1ULL, 32);
    OSData *arg = OSData::withBytes(buf, sizeof buf);
    OSObject *params[3] = {inst, mid, arg}, *res = nullptr;
    IOReturn r = (inst && mid && arg) ? amw0->evaluateObject("WMBA", &res, params, 3) : kIOReturnNoMemory;
    OSSafeReleaseNULL(inst); OSSafeReleaseNULL(mid); OSSafeReleaseNULL(arg);
    OSData *d = OSDynamicCast(OSData, res);
    bool ok = r == kIOReturnSuccess && d && d->getLength() >= 0x24;
    if (ok) memcpy(out, (const uint8_t *)d->getBytesNoCopy() + 0x14, 16);
    OSSafeReleaseNULL(res);
    return ok && out[0] == 0;                          // saida[0] = 0: sucesso
}

static uint32_t tmoSecs(uint32_t b) {                  // 6 bits de valor + 2 de unidade -> segundos
    static const uint32_t mul[4] = {1, 60, 3600, 86400};
    return (b & 0x3F) * mul[(b >> 6) & 3];
}
static uint32_t tmoBits(uint32_t s) {                  // segundos -> valor/unidade
    if (s == 0) return 0;
    if (s < 64) return s;
    if (s < 64 * 60) return (1u << 6) | ((s + 59) / 60);
    return (2u << 6) | ((s + 3599) / 3600 > 63 ? 63 : (s + 3599) / 3600);
}

bool G15Fan::kbdTimeoutRead() {
    uint32_t in[4] = {1, 0, 0, 0}, out[4] {};
    if (!smbios(4, 11, in, out)) return false;
    OSDictionary *t = OSDictionary::withCapacity(2);
    OSNumber *b = OSNumber::withNumber(tmoSecs(out[1] >> 24), 32), *a = OSNumber::withNumber(tmoSecs(out[2] >> 24), 32);
    if (t && a && b) { t->setObject("Batt", b); t->setObject("AC", a); setProperty("KbdTimeout", t); }
    OSSafeReleaseNULL(t); OSSafeReleaseNULL(a); OSSafeReleaseNULL(b);
    return true;
}

bool G15Fan::kbdTimeoutWrite(uint32_t secs) {          // le o estado e regrava so os tempos (como o dell-laptop)
    uint32_t in[4] = {1, 0, 0, 0}, cur[4] {}, out[4] {};
    if (!smbios(4, 11, in, cur)) return false;
    uint32_t tb = tmoBits(secs);
    in[0] = 2;
    in[1] = (cur[1] & 0x00FFFFFF) | (tb << 24);
    in[2] = (cur[2] & 0x00FF00FF) | (tb << 24);
    bool ok = smbios(4, 11, in, out);
    LOG("tempo da luz do teclado %u s (%s)", secs, ok ? "ok" : "erro");
    kbdTimeoutRead();
    return ok;
}

bool G15Fan::enumerate() {
    uint32_t d;
    if (!wmax(0x14, 0x02, 0, 0, &d)) return false;
    int nf = d & 0xFF, nt = (d >> 8) & 0xFF, nu = (d >> 16) & 0xFF, np = (d >> 24) & 0xFF;
    if (nf > MAXRES || nt > MAXRES || nu > MAXRES || np > MAXRES) { LOG("descricao invalida 0x%08x", d); return false; }
    uint32_t id;
    for (int i = 0; i < nf; i++) {
        if (!wmax(0x14, 0x03, (uint8_t)i, 0, &id)) return false;
        fans[nfans] = id & 0xFF;
        wmax(0x14, 0x08, fans[nfans], 0, &fanMin[nfans]);
        wmax(0x14, 0x09, fans[nfans], 0, &fanMax[nfans]);
        nfans++;
    }
    for (int i = 0; i < nt; i++) {
        if (!wmax(0x14, 0x03, (uint8_t)(nf + i), 0, &id)) return false;
        temps[ntemps++] = id & 0xFF;
    }
    for (int i = 0; i < np; i++) {                    // alguns firmwares anunciam perfis demais: para no 1o erro
        if (!wmax(0x14, 0x03, (uint8_t)(nf + nt + nu + i), 0, &id)) break;
        profiles[nprofiles++] = id & 0xFF;
    }
    LOG("%d ventoinhas, %d sensores, %d perfis", nfans, ntemps, nprofiles);
    return nfans > 0;
}

void G15Fan::refresh() {
    OSArray *fa = OSArray::withCapacity((unsigned)nfans);
    OSDictionary *td = OSDictionary::withCapacity((unsigned)ntemps);
    OSArray *pa = OSArray::withCapacity((unsigned)nprofiles);
    if (!fa || !td || !pa) { OSSafeReleaseNULL(fa); OSSafeReleaseNULL(td); OSSafeReleaseNULL(pa); return; }
    uint32_t v;
    for (int i = 0; i < nfans; i++) {
        OSDictionary *f = OSDictionary::withCapacity(5);
        if (!f) continue;
        auto put = [f](const char *k, uint32_t x) { OSNumber *n = OSNumber::withNumber(x, 32); if (n) { f->setObject(k, n); n->release(); } };
        put("ID", fans[i]); put("Min", fanMin[i]); put("Max", fanMax[i]);
        if (wmax(0x14, 0x05, fans[i], 0, &v)) put("RPM", v);
        if (wmax(0x14, 0x0C, fans[i], 0, &v)) put("Boost", v);
        fa->setObject(f); f->release();
    }
    for (int i = 0; i < ntemps; i++) {
        if (!wmax(0x14, 0x04, temps[i], 0, &v)) continue;
        char k[8]; snprintf(k, sizeof k, "0x%02x", temps[i]);
        OSNumber *n = OSNumber::withNumber(v, 32);
        if (n) { td->setObject(k, n); n->release(); }
    }
    for (int i = 0; i < nprofiles; i++) {
        OSNumber *n = OSNumber::withNumber(profiles[i], 32);
        if (n) { pa->setObject(n); n->release(); }
    }
    setProperty("Fans", fa); setProperty("Temps", td); setProperty("Profiles", pa);
    fa->release(); td->release(); pa->release();
    if (wmax(0x14, 0x0B, 0, 0, &v)) setProperty("Profile", v, 32);
    if (wmax(0x25, 0x02, 0, 0, &v)) setProperty("GMode", v != 0);
    UInt32 sd;                                         // SSDT-RTXOFF: PPS3/PPS0 do PEG1 rodaram? RTX desligada?
    if (acpi->evaluateInteger("GSLP", &sd) == kIOReturnSuccess) setProperty("SleepDebug", sd, 32);
}

void G15Fan::publishHooks() {                     // "SleepHooks" no ioreg (o IOLog do kext nao chega ao log)
    char b[160];
    snprintf(b, sizeof b, "peg1 %s; avisos sono %u acordar %u; PEG1 ->0 %u ->on %u; GOFF %u GONN %u%s",
             peg1 ? "ok" : "nao achado", hk[0], hk[1], hk[2], hk[3], hk[4], hk[5], rtxBootOff ? "; RTX desligada desde o boot" : "");
    setProperty("SleepHooks", b);
}

void G15Fan::callRtx(const char *m, int counter) {   // GOFF/GONN do SSDT-RTXKEXT
    UInt32 r = 0, sd = 0;
    if (pegLdis && m[1] == 'O' && m[2] == 'N') pegLinkDisable(false);   // GONN: link de volta antes da energia
    IOLockLock(lock);
    IOReturn e = acpi->evaluateInteger(m, &r);
    acpi->evaluateInteger("GSLP", &sd);
    IOLockUnlock(lock);
    hk[counter]++;
    LOG("%s (0x%x) %s, SleepDebug 0x%08x", m, e, e == kIOReturnSuccess ? "ok" : "erro", sd);
    setProperty("SleepDebug", sd, 32); publishHooks();
}

// 09/11/2026: no Deep Idle o macOS nao chama o _PSW de ninguem, entao o EC nunca e "armado" e a tampa e o botao de
// ligar nao acordam (so o USB e o relogio). LID0._PSW(1) = EEAC(2,1) e PBTN._PSW(1) = EEAC(1,1) pedem ao EC para
// acionar o GPE 24 (o _PRW deles) nesses eventos, como num sono S3. Arma no aviso de sono, desarma ao acordar.
// 09/11: tentativa de ligar o GPE 24 direto no GPE0_EN (I/O 0x1870) REMOVIDA: a escrita nao pegava (lia 0 antes e
// depois) e regravava a palavra inteira (risco de apagar outros bits). O GPE 24 e o GPE de eventos do EC (_L18), que o
// macOS nao atende no Deep Idle; acordar pela tampa/botao exigiria o tratamento de EC no s2idle do Linux.
void G15Fan::armWake(UInt32 on) {
    // 09/11: o caminho absoluto a partir do AMWW volta 0xe00002c2 (BadArgument): chama o _PSW no proprio dispositivo
    // ACPI (IOACPIPlane:/_SB/LID0 e /_SB/PBTN).
    static const char *const devs[] = {"/_SB/LID0", "/_SB/PBTN"};
    IOReturn r[2] = {kIOReturnNotFound, kIOReturnNotFound};
    const IORegistryPlane *plane = IORegistryEntry::getPlane("IOACPIPlane");
    IOLockLock(lock);
    for (int i = 0; i < 2 && plane; i++) {
        IORegistryEntry *e = IORegistryEntry::fromPath(devs[i], plane);
        auto d = OSDynamicCast(IOACPIPlatformDevice, e);
        OSNumber *n = OSNumber::withNumber(on, 32);
        OSObject *params[1] = {n};
        if (d && n) r[i] = d->evaluateObject("_PSW", nullptr, params, 1);
        if (n) n->release();
        if (e) e->release();
    }
    IOLockUnlock(lock);
    wk[on ? 0 : 1]++; wk[2] = r[0]; wk[3] = r[1];
    setProperty("WakeArm", wk, sizeof wk);
    LOG("EC %s para acordar: tampa 0x%x botao 0x%x", on ? "armado" : "desarmado", r[0], r[1]);
}

// 09/11/2026: o log com acpi=0xC mostrou que o macOS JA arma o GPE 0x18 da tampa/botao no repouso
// ("LID0: GPE[18] type 1 can wake"), mas o EC nunca o aciona. No Modern Standby o Windows/Linux chamam o _DSM Intel do
// \_SB.PEPD: 3 (tela apagada) e 5 (entrada) ao dormir, 6 (saida) e 4 (tela acesa) ao acordar. A 5 faz EISC(0x81,0xB9,1)
// = avisa o EC do standby (com o XOSI, OIDE >= 1), mais GUAM(1), XHCI.PSLI(5), GPRV; a 4/6 desfazem. O macOS nao chama
// nada disso (o SSDT-PEPS0 de 25/10 usava o _PS3 do LPCB, que o macOS nao roda no Deep Idle). Aqui o kext chama.
IOReturn G15Fan::pepDsm(UInt32 fn) {
    static const uint8_t uuid[16] = {0xa0,0x40,0xeb,0xc4,0xd2,0x6c,0xe2,0x11,0xbc,0xfd,0x08,0x00,0x20,0x0c,0x9a,0x66};
    const IORegistryPlane *plane = IORegistryEntry::getPlane("IOACPIPlane");
    IORegistryEntry *e = plane ? IORegistryEntry::fromPath("/_SB/PEPD", plane) : nullptr;
    auto d = OSDynamicCast(IOACPIPlatformDevice, e);
    OSData *u = OSData::withBytes(uuid, sizeof uuid);
    OSNumber *rev = OSNumber::withNumber(0ULL, 32), *f = OSNumber::withNumber(fn, 32);
    OSArray *pkg = OSArray::withCapacity(1);
    IOReturn r = kIOReturnNotFound;
    if (d && u && rev && f && pkg) {
        OSObject *params[4] = {u, rev, f, pkg};
        OSObject *res = nullptr;
        r = d->evaluateObject("_DSM", &res, params, 4);
        if (res) res->release();
    }
    if (u) u->release(); if (rev) rev->release(); if (f) f->release(); if (pkg) pkg->release();
    if (e) e->release();
    return r;
}

void G15Fan::pepNotify(bool enter) {
    if (pepOff || enter == pepIn) return;
    IOLockLock(lock);
    if (enter) { pep[2] = pepDsm(3); pep[3] = pepDsm(5); pep[0]++; }
    else       { pep[4] = pepDsm(6); pep[5] = pepDsm(4); pep[1]++; }
    IOLockUnlock(lock);
    pepIn = enter;
    setProperty("PepDsm", pep, sizeof pep);
    LOG("Modern Standby %s: 0x%x 0x%x", enter ? "entrada (3,5)" : "saida (6,4)", pep[enter ? 2 : 4], pep[enter ? 3 : 5]);
}

IOReturn G15Fan::sleepWake(void *target, void *, UInt32 msg, IOService *, void *, vm_size_t) {
    auto self = static_cast<G15Fan *>(target);
    if (msg == kIOMessageSystemWillSleep) {          // ~90 s antes dos drivers: so marca
        self->systemSleeping = true; self->hk[0]++; self->publishHooks();
        self->armWake(1);
        self->pepNotify(true);
    } else if (msg == kIOMessageSystemWillPowerOn) { // antes do GFX0/NVRM acordarem: religa a RTX
        self->hk[1]++;
        // RtxPm parada (10/11): o NVRM continua no estado 0 depois do sono, entao a RTX fica cortada; religar aqui a
        // deixava ligada sem driver. Quem religa e o "ligar" (GONN no powerStateWillChangeTo do PEG1).
        if (self->hasRtx && !self->rtxBootOff && !self->rtxIdle) self->callRtx("GONN", 5);
        self->systemSleeping = false;
        self->pepNotify(false);
        self->armWake(0);
    } else if (msg == kIOMessageSystemWillNotSleep) { // sono cancelado
        self->systemSleeping = false;
        self->pepNotify(false);
    }
    return kIOReturnSuccess;
}

IOReturn G15Fan::powerStateDidChangeTo(IOPMPowerFlags, unsigned long state, IOService *who) {
    if (who == peg1 && state == 0 && systemSleeping) {   // PEG1 desligado no sono: o NVRM ja parou a RTX
        hk[2]++;
        callRtx("GOFF", 4);
    } else if (who == peg1 && state == 0 && rtxIdle) {   // "imitar o repouso" (RtxPm): mesmo caminho fora do sono
        rp[2]++;
        if (rtxIdleCut && !rtxBootOff) { rp[3]++; callRtx("GOFF", 4); }
        publishRtxPm();
    } else if (who == peg1 && rtxIdle) publishRtxPm();
    return IOPMAckImplied;
}

IOReturn G15Fan::powerStateWillChangeTo(IOPMPowerFlags, unsigned long state, IOService *who) {
    if (who == peg1 && state > 0) {                   // PEG1 vai ligar: reserva do GONN (nao faz nada se ja ligada)
        hk[3]++;
        UInt32 sd = 0;
        if (!rtxBootOff && acpi->evaluateInteger("GSLP", &sd) == kIOReturnSuccess && (sd & 0x10000)) callRtx("GONN", 5);
        else publishHooks();
    }
    return IOPMAckImplied;
}

bool G15Fan::pciPublished(void *target, void *, IOService *dev, IONotifier *) {
    auto self = static_cast<G15Fan *>(target);
    auto path = OSDynamicCast(OSString, dev->getProperty("acpi-path"));
    if (self->peg1 || !path) return true;
    const char *c = path->getCStringNoCopy(), *k = "/PEG1@";   // acpi-path ".../_SB/PC00/PEG1@10000"
    bool found = false;
    for (unsigned i = 0; !found && i + 6 <= path->getLength(); i++) found = !strncmp(c + i, k, 6);
    if (!found) return true;
    self->peg1 = dev; dev->retain();
    IOPMPowerFlags f = dev->registerInterestedDriver(self);
    LOG("PEG1 %s: interessado no estado de energia (flags 0x%lx)", path->getCStringNoCopy(), (unsigned long)f);
    self->publishHooks();
    self->publishRtxPm();                              // "RtxParked" = false desde o boot (o G15.app ve que ha RtxPm)
    return true;
}


bool G15Fan::gameShift(bool on) {                    // mesma ordem do alienware-wmi: le, alterna so se precisar
    uint32_t s;
    if (!wmax(0x25, 0x02, 0, 0, &s)) return false;
    return (s != 0) == on || wmax(0x25, 0x01, 0, 0, nullptr);
}

bool G15Fan::activate(uint8_t p) {
    bool ok = gameShift(p == GMODE) && wmax(0x15, 0x01, p, 0, nullptr);
    if (ok && p != GMODE) lastProfile = p;
    LOG("perfil 0x%02x%s (%s)", p, p == GMODE ? " = G-Mode" : "", ok ? "ok" : "erro");
    return ok;
}

IOService *G15Fan::probe(IOService *provider, SInt32 *score) {
    auto dev = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!dev || dev->validateObject("WMAX") != kIOReturnSuccess) return nullptr;   // so o AMWW tem WMAX
    return IOService::probe(provider, score);
}

// Diagnostico do RTD3 da NullMoth 2.9 (10/11): o NVRM sobe pelos provedores da RTX ate o PC00 e roda
// "\_SB.PC00.PEG1.PG01._OFF" pelo caminho completo; volta 0xe00002c2. Aqui so LEITURA: o _STA do mesmo recurso por
// caminho completo e relativo, a partir do PC00, do PEG1 e do nosso AMWW, e o validateObject do _OFF. Registro "RTD3Probe".
static void g15Rtd3Probe(IOService *self, IOACPIPlatformDevice *own) {
    auto pc00 = OSDynamicCast(IOACPIPlatformDevice, IORegistryEntry::fromPath("IOACPIPlane:/_SB/PC00"));
    auto peg1 = OSDynamicCast(IOACPIPlatformDevice, IORegistryEntry::fromPath("IOACPIPlane:/_SB/PC00/PEG1@10000"));
    char b[640]; int n = 0; UInt32 v;
    auto t = [&](const char *tag, IOACPIPlatformDevice *d, const char *name) {
        if (!d) { n += snprintf(b + n, sizeof b - n, "%s=sem-no ", tag); return; }
        v = 0xFFFFFFFF; IOReturn r = d->evaluateInteger(name, &v);
        n += snprintf(b + n, sizeof b - n, "%s=0x%x/%u ", tag, r, v);
    };
    t("pc00_abs", pc00, "\\_SB.PC00.PEG1.PG01._STA");
    t("amww_abs", own, "\\_SB.PC00.PEG1.PG01._STA");
    t("peg1_rel", peg1, "PG01._STA");
    t("pc00_rel", pc00, "PEG1.PG01._STA");
    t("pc00_abs_noslash", pc00, "_SB.PC00.PEG1.PG01._STA");
    // controle (10/11): o GSLP do nosso AMWW funciona pelo nome simples; pelo caminho com pontos?
    t("amww_gslp", own, "GSLP");
    t("amww_gslp_abs", own, "\\_SB.AMWW.GSLP");
    t("pc00_gslp_abs", pc00, "\\_SB.AMWW.GSLP");
    if (pc00) n += snprintf(b + n, sizeof b - n, "pc00_val_off=0x%x peg1_val_off=0x%x",
        pc00->validateObject("\\_SB.PC00.PEG1.PG01._OFF"), peg1 ? peg1->validateObject("PG01._OFF") : 0xdead);
    self->setProperty("RTD3Probe", b);
    g15fl::logf("G15Fan: RTD3Probe %s", b);
    OSSafeReleaseNULL(pc00); OSSafeReleaseNULL(peg1);
}

static void muxBootStart(G15Fan *fan);

bool G15Fan::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    g15fl::init("g15fan");
    acpi = OSDynamicCast(IOACPIPlatformDevice, provider);
    lock = IOLockAlloc();
    if (!acpi || !lock) return false;
    acpi->retain();
    IOLockLock(lock);
    bool ok = enumerate();
    uint32_t cur;
    if (ok && wmax(0x14, 0x0B, 0, 0, &cur) && (cur & 0xFF) != GMODE) lastProfile = cur & 0xFF;
    if (ok) refresh();
    IOLockUnlock(lock);
    if (!ok) { LOG("WMAX nao respondeu a descricao do sistema"); return false; }
    {   // \_SB.AMW0 (PNP0C14 com WMBA): tempo da luz do teclado pelo SMBIOS da Dell
        OSDictionary *m = nameMatching("PNP0C14");
        OSIterator *it = m ? getMatchingServices(m) : nullptr;
        OSSafeReleaseNULL(m);
        while (OSObject *o = it ? it->getNextObject() : nullptr) {
            auto dev = OSDynamicCast(IOACPIPlatformDevice, o);
            if (dev && dev->validateObject("WMBA") == kIOReturnSuccess) { amw0 = dev; amw0->retain(); break; }
        }
        OSSafeReleaseNULL(it);
        IOLockLock(lock);
        bool kt = amw0 && kbdTimeoutRead();
        IOLockUnlock(lock);
        LOG("SMBIOS (AMW0.WMBA): %s", amw0 ? (kt ? "tempo da luz lido" : "sem resposta") : "nao achado");
    }
    registerService();
    { char pb[4]; if (PE_parse_boot_argn("-g15fan-rtd3probe", pb, sizeof pb)) g15Rtd3Probe(this, acpi); }   // diagnostico do RTD3
    { char b[4]; pepOff = PE_parse_boot_argn("-g15fan-pep-off", b, sizeof b); }   // sem os avisos de Modern Standby
    { char b[4]; rtxIdleCut = PE_parse_boot_argn("-g15fan-rtxpm-corte", b, sizeof b); }   // RtxPm com GOFF
    { char b[4];   // gmux: painel na RTX no boot; com -g15muxrtx-tarde so quando o NVRM carrega (G15PM pede "MuxBootNow")
      if (PE_parse_boot_argn("-g15muxrtx", b, sizeof b) && !PE_parse_boot_argn("-g15muxrtx-tarde", b, sizeof b)) muxBootStart(this); }
    sleepNotifier = registerPrioritySleepWakeInterest(sleepWake, this);   // sempre (armar o EC); a RTX so com o SSDT
    if (acpi->validateObject("GOFF") == kIOReturnSuccess && acpi->validateObject("GONN") == kIOReturnSuccess) {
        hasRtx = true;
        OSDictionary *m = serviceMatching("IOPCIDevice");
        if (m) { pciNotifier = addMatchingNotification(gIOFirstPublishNotification, m, pciPublished, this); m->release(); }
        LOG("SSDT-RTXKEXT: RTX desligada no sono %s", sleepNotifier && pciNotifier ? "ativo" : "(registro falhou)");
        UInt32 bo = 0;
        if (acpi->evaluateInteger("GBOF", &bo) == kIOReturnSuccess && bo) {   // modo bateria: RTX desligada ja
            rtxBootOff = true;
            callRtx("GOFF", 4);
        }
        publishHooks();
    }
    return true;
}

void G15Fan::stop(IOService *provider) {
    if (sleepNotifier) { sleepNotifier->remove(); sleepNotifier = nullptr; }
    if (pciNotifier) { pciNotifier->remove(); pciNotifier = nullptr; }
    if (peg1) { peg1->deRegisterInterestedDriver(this); OSSafeReleaseNULL(peg1); }
    OSSafeReleaseNULL(acpi);
    OSSafeReleaseNULL(amw0);
    IOService::stop(provider);
}

void G15Fan::free() {
    if (lock) { IOLockFree(lock); lock = nullptr; }
    IOService::free();
}

// 10/11/2026 "imitar o repouso": no sono o IOPM leva o NVRM ao estado 0 (gpuSuspend da NullMoth: para canais, salva o
// PCI, RM STANDBY), o IOPCIFamily desce PEGP/fn1/ponte e o G15Fan chama o GOFF quando o PEG1 chega a 0. Aqui o mesmo
// pedido e feito com o sistema acordado: changePowerStateTo(0) no NVRM (e, no modo 2, no NMXAudioDevice/NMXAudio, que
// seguram a funcao 1 = audio HDMI). Modo 1 devolve tudo ao estado 1 (o GONN sai do powerStateWillChangeTo do PEG1, se
// o GOFF tiver rodado). Sem -g15fan-rtxpm-corte o GOFF nao e chamado: so mede ate onde a arvore desce.
// Propriedade "RtxPm": pedidos, estados atuais (PEG1 PEGP fn1 NVRM) e contadores. "RtxParked" (bool): pedido de parada
// em vigor (o G15.app usa com o bit 0x10000 do SleepDebug = energia cortada). Escrita: root ou o usuario da sessao.
static IOService *findOne(const char *cls) {
    auto m = IOService::serviceMatching(cls);
    auto it = m ? IOService::getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    auto s = it ? OSDynamicCast(IOService, it->getNextObject()) : nullptr;
    if (s) s->retain();
    OSSafeReleaseNULL(it);
    return s;
}

static IOService *pmParent(IOService *s) {         // pai no plano de energia (pula o IOPowerConnection)
    auto c = s ? s->getParentEntry(gIOPowerPlane) : nullptr;
    return c ? OSDynamicCast(IOService, c->getParentEntry(gIOPowerPlane)) : nullptr;
}

void G15Fan::publishRtxPm() {
    auto nv = findOne("NVRM");
    auto pegp = pmParent(nv);
    auto aud = findOne("NMXAudioDevice");
    auto fn1 = pmParent(aud);
    char b[200];
    snprintf(b, sizeof b, "%s; estados PEG1 %ld PEGP %ld fn1 %ld NVRM %ld; pedidos ->0 %u ->1 %u; PEG1 ->0 %u; GOFF %u; achados 0x%x; modo %u%s",
             rtxIdle ? "parada" : "normal", peg1 ? (long)peg1->getPowerState() : -1L, pegp ? (long)pegp->getPowerState() : -1L,
             fn1 ? (long)fn1->getPowerState() : -1L, nv ? (long)nv->getPowerState() : -1L,
             rp[0], rp[1], rp[2], rp[3], rp[4], rp[5], rtxIdleCut ? "; corte ligado" : "; sem corte (seco)");
    setProperty("RtxPm", b);
    setProperty("RtxParked", rtxIdle);
    OSSafeReleaseNULL(nv); OSSafeReleaseNULL(aud);
}

int G15Fan::rtxPm(uint32_t mode) {                    // 0 NVRM ->0; 2 NVRM e audio ->0; 1 tudo ->1
    if (mode > 2) return kIOReturnBadArgument;
    if (mode != 1 && rtd3Seen) { LOG("RtxPm: recusado, o RM da NVIDIA executa o RTD3 (G15RtxPower)"); return kIOReturnNotPermitted; }
    const char *cls[] {"NVRM", "NMXAudioDevice", "NMXAudio"};
    unsigned n = mode == 0 ? 1 : 3;
    uint32_t found = 0;
    // 10/11: depois de um sono com a RTX parada o IOPCIFamily acorda a ponte (PEG1 em 2) mas a RTX continua cortada, e
    // o PEG1 nao passa mais pelo powerStateWillChangeTo (onde sai o GONN). Entao o "ligar" religa a energia aqui antes.
    UInt32 sd = 0;
    if (mode == 1 && hasRtx && !rtxBootOff && acpi->evaluateInteger("GSLP", &sd) == kIOReturnSuccess && (sd & 0x10000))
        callRtx("GONN", 5);
    for (unsigned i = 0; i < n; i++) {
        auto s = findOne(cls[i]);
        if (!s) continue;
        found |= 1u << i;
        IOReturn e = s->changePowerStateTo(mode == 1 ? 1 : 0);
        LOG("RtxPm: %s changePowerStateTo(%u) = 0x%x", cls[i], mode == 1 ? 1 : 0, e);
        s->release();
    }
    rp[4] = found; rp[5] = mode;
    if (mode == 1) { rp[1]++; rtxIdle = false; } else { rp[0]++; rtxIdle = true; }
    publishRtxPm();
    return (found & 1) ? kIOReturnSuccess : kIOReturnNotFound;
}

// (22/11, projeto GC6 E3c, docs/RTX-GC6.md) Corte de energia para o RTD3 do proprio RM da NVIDIA: o NVRM do fork
// (nvrmdynpm=2) decide e executa o GC6 e chama callPlatformFunction("G15RtxPower", true, op, &ms) aqui, direto entre
// kexts, sem o IOPM para a GPU (a funcao 0 continua no estado 2 do IOPM o tempo todo).
//   op 0 (corte; o NVRM ja fez o GC6 do RM e o D3hot da funcao 0): a funcao 1 (audio HDMI, NMXAudio, cujo codigo nao e
//        nosso) so para pelo IOPM: changePowerStateTo(0) no NMXAudioDevice/NMXAudio e espera o IOPCIDevice dela chegar
//        a 0 (ate 3 s; senao devolve o audio a 1 e responde kIOReturnBusy, e o NVRM fica sem corte, so GC6 + D3hot).
//        Depois GOFF (PG01._OFF, o _PR3 do Linux). O PEG1 fica em D0 (o D3hot dele com o corte travou em 10/11).
//   op 1 (religar, no contexto do RM, sincrono): GONN (PG01._ON -> PGON espera a RTX responder no PCI), depois o
//        audio de volta a 1 (assincrono, nao segura a volta da GPU).
// Sucesso pelo bit 16 do GSLP (RTX cortada agora). Contadores: propriedade "Rtd3Power". RtxPm (G15.app) e recusado
// depois que o NVRM usou isto (dois donos da energia = a trava de 21/11).
void G15Fan::publishRtd3() {
    char b[200];
    snprintf(b, sizeof b, "cortes %u religadas %u audio ocupado %u falhas GOFF %u GONN %u; ms GOFF %u GONN %u espera audio %u; %s",
             rt[0], rt[1], rt[2], rt[3], rt[4], rt[5], rt[6], rt[7], rtd3Cut ? "cortada" : "ligada");
    setProperty("Rtd3Power", b);
}
static uint32_t msSince(uint64_t t0) { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns); return (uint32_t)(ns / 1000000ull); }
IOReturn G15Fan::rtd3Power(uint32_t op, uint32_t *msOut) {
    if (!hasRtx || rtxBootOff) return kIOReturnUnsupported;
    if (op > 1) return kIOReturnBadArgument;
    rtd3Seen = true;
    const char *aud[] {"NMXAudioDevice", "NMXAudio"};
    UInt32 sd = 0;
    uint64_t t0 = mach_absolute_time();
    IOReturn ret = kIOReturnSuccess;
    if (op == 0) {
        if (rtxIdle) return kIOReturnNotPermitted;     // RtxPm antigo em vigor: nao mexer
        for (auto c : aud) if (auto sv = findOne(c)) { sv->changePowerStateTo(0); sv->release(); }
        auto a = findOne("NMXAudioDevice");
        auto fn1 = pmParent(a);
        uint32_t w = 0;
        while (fn1 && fn1->getPowerState() > 0 && w < 3000) { IOSleep(20); w += 20; }
        const bool audOff = !fn1 || fn1->getPowerState() == 0;
        OSSafeReleaseNULL(a);
        rt[7] = w;
        if (!audOff) {
            for (auto c : aud) if (auto sv = findOne(c)) { sv->changePowerStateTo(1); sv->release(); }
            rt[2]++; publishRtd3();
            LOG("Rtd3Power: audio HDMI nao parou em %u ms, sem corte", w);
            return kIOReturnBusy;
        }
        t0 = mach_absolute_time();
        callRtx("GOFF", 4);
        rt[5] = msSince(t0);
        acpi->evaluateInteger("GSLP", &sd);
        if (sd & 0x10000) { rtd3Cut = true; rt[0]++; }
        else { rt[3]++; ret = kIOReturnError; for (auto c : aud) if (auto sv = findOne(c)) { sv->changePowerStateTo(1); sv->release(); } }
    } else {
        callRtx("GONN", 5);
        rt[6] = msSince(t0);
        acpi->evaluateInteger("GSLP", &sd);
        if (!(sd & 0x10000)) rt[1]++; else { rt[4]++; ret = kIOReturnError; }
        if (rtd3Cut || !(sd & 0x10000)) for (auto c : aud) if (auto sv = findOne(c)) { sv->changePowerStateTo(1); sv->release(); }
        rtd3Cut = (sd & 0x10000) != 0;
    }
    if (msOut) *msOut = op == 0 ? rt[5] : rt[6];
    publishRtd3();
    return ret;
}

// (10/11) Religar sob demanda: o G15PM intercepta a abertura de um cliente no NVAccel (programa pedindo a RTX) e chama
// callPlatformFunction("G15RtxWake") aqui (entre kexts, sem ligacao direta). Com a RTX parada: RtxPm(1) (GONN e o
// IOPM acorda NVRM/audio) e espera o NVRM chegar ao estado 1 (ate 8 s), para o programa so continuar com a GPU pronta.
// p1 (opcional, uint32_t*): devolve o tempo de espera em ms (0xFFFFFFFF = nao acordou a tempo).
IOReturn G15Fan::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo("G15RtxPower")) return rtd3Power((uint32_t)(uintptr_t)p1, static_cast<uint32_t *>(p2));
    if (!name || !name->isEqualTo("G15RtxWake")) return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
    uint32_t ms = 0;
    const bool was = rtxIdle;
    if (was) rtxPm(1);
    // espera tambem quando outro programa acabou de pedir (rtxIdle ja falso, NVRM ainda acordando)
    auto nv = findOne("NVRM");
    while (nv && nv->getPowerState() < 1 && ms < 8000) { IOSleep(50); ms += 50; }
    if (nv && nv->getPowerState() < 1) ms = 0xFFFFFFFF;
    OSSafeReleaseNULL(nv);
    if (was) { LOG("RtxPm: religada sob demanda (%u ms)", ms); publishRtxPm(); }
    if (p1) *static_cast<uint32_t *>(p1) = ms;
    return kIOReturnSuccess;
}

// (#87, 10/11) "PcieLinks": so LEITURA do config space de cada IOPCIDevice com capacidade PCIe, para achar o link fora
// de L1 que prende o pacote em PC2 (PKGC_BREAK_CAUSE_NOT_L1). Pedido: {"PcieLinks": qualquer} (tools/macos-pcielinks.py).
// Por dispositivo (chave = pcidebug): ASPM suportado/ligado (LNKCAP 11:10, LNKCTL 1:0), clkpm, link desligado (LNKCTL 4),
// LNKSTA (velocidade, largura, DLL ativo), LTR ligado (DEVCTL2 10), estado D (PMCSR), L1SS CTL1 e LTR max (snoop/no).
// Nao le os filhos do PEG1 com a RTX parada (placa sem energia).
void G15Fan::publishPcieLinks() {
    OSDictionary *out = OSDictionary::withCapacity(16);
    OSDictionary *m = serviceMatching("IOPCIDevice");
    OSIterator *it = m ? getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    while (OSObject *o = (it && out) ? it->getNextObject() : nullptr) {
        auto dev = OSDynamicCast(IOPCIDevice, o);
        if (!dev) continue;
        if (peg1 && rtxIdle) {   // RTX parada: nao ler as funcoes dela (PEG1 -> IOPCI2PCIBridge -> funcao)
            IORegistryEntry *par = dev->getParentEntry(gIOServicePlane);
            if (par == peg1 || (par && par->getParentEntry(gIOServicePlane) == peg1)) continue;
        }
        auto dbg = OSDynamicCast(OSString, dev->getProperty("pcidebug"));
        UInt8 pe = 0;
        if (!dev->findPCICapability(kIOPCIPCIExpressCapability, &pe) || !pe) continue;
        UInt32 lcap = dev->configRead32(pe + 0x0C);
        UInt16 lctl = dev->configRead16(pe + 0x10), lsta = dev->configRead16(pe + 0x12);
        UInt16 dctl2 = dev->configRead16(pe + 0x28);
        UInt8 pm = 0; UInt16 pmcsr = 0xFFFF;
        if (dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) && pm) pmcsr = dev->configRead16(pm + 4);
        IOByteCount l1 = 0, lt = 0; UInt32 l1c = 0xFFFFFFFF, ltr = 0xFFFFFFFF;
        if (dev->extendedFindPCICapability(kIOPCIExpressL1PMSubstatesCapability, &l1) && l1) l1c = dev->configRead32(l1 + 8);
        if (dev->extendedFindPCICapability(kIOPCIExpressLatencyTolerenceReportingCapability, &lt) && lt) ltr = dev->configRead32(lt + 4);
        char b[200];
        snprintf(b, sizeof b, "%s aspm sup %u lig %u clkpm %u desl %u | sta 0x%04x g%u x%u dll %u | ltr %u | D%u | l1ss 0x%08x | ltrmax 0x%08x",
                 dev->getName(), (unsigned)((lcap >> 10) & 3), lctl & 3u, (lctl >> 8) & 1u, (lctl >> 4) & 1u,
                 lsta, lsta & 0xFu, (lsta >> 4) & 0x3Fu, (lsta >> 13) & 1u, (dctl2 >> 10) & 1u, pmcsr & 3u, l1c, ltr);
        OSString *v = OSString::withCString(b);
        if (v) { out->setObject(dbg ? dbg->getCStringNoCopy() : dev->getName(), v); v->release(); }
    }
    OSSafeReleaseNULL(it);
    if (out) { setProperty("PcieLinks", out); out->release(); }
}

// (#87, 10/11) Teste MANUAL, nada no boot: com a RTX parada e cortada (GOFF), o PEG1 fica em D0 com o link ativo e o
// pacote nao passa de PC2 (NOT_L1). {"PegLinkDisable": 1} poe o Link Disable (LNKCTL bit 4) do PEG1; so aceita com a
// RTX parada e o GOFF feito (GSLP bit 16). {"PegLinkDisable": 0} tira; o GONN (callRtx) tambem tira antes de religar.
// (O D3hot do PEG1 com o corte travou o G15 em 10/11 de manha; o Link Disable deixa a porta em D0.)
// Registro "PegLdis": estado, LNKCTL e LNKSTA depois. Se travar, reiniciar desfaz (nada fica gravado).
IOReturn G15Fan::pegLinkDisable(bool on) {
    auto dev = OSDynamicCast(IOPCIDevice, peg1);
    if (!dev) return kIOReturnNotFound;
    UInt32 sd = 0;
    acpi->evaluateInteger("GSLP", &sd);
    if (on && (!rtxIdle || !(sd & 0x10000))) return kIOReturnNotReady;   // so com a RTX parada e sem energia
    UInt8 pe = 0;
    if (!dev->findPCICapability(kIOPCIPCIExpressCapability, &pe) || !pe) return kIOReturnUnsupported;
    UInt16 c = dev->configRead16(pe + 0x10);
    dev->configWrite16(pe + 0x10, on ? (UInt16)(c | 0x10) : (UInt16)(c & ~0x10));
    pegLdis = on;
    IOSleep(on ? 20 : 100);
    UInt16 c2 = dev->configRead16(pe + 0x10), st = dev->configRead16(pe + 0x12);
    char b[120];
    snprintf(b, sizeof b, "%s; LNKCTL 0x%04x -> 0x%04x; LNKSTA 0x%04x (dll %u); GSLP 0x%08x",
             on ? "link desligado" : "link liberado", c, c2, st, (st >> 13) & 1u, sd);
    setProperty("PegLdis", b);
    LOG("PegLdis: %s", b);
    return kIOReturnSuccess;
}

// (17/11) Teste MANUAL do ASPM L1 no link da RTX (docs/RTX-TRAVAS.md, nvrmaspm). A porta PEG1 da CPU anuncia ASPM
// "nenhum" (LNKCAP 11:10 = 0, gravado uma vez pelo BIOS) e o NullMoth recusa; o driver da NVIDIA no Windows liga o L1
// por conta propria nas plataformas que conhece (Optimus + bateria/silencioso no G15). LNKCTL e gravavel: aqui
// {"PegAspm": 2} liga L1 (bits 1:0 = 2) no PEG1 e depois nas funcoes 1:0:0 e 1:0:1 (porta primeiro, como o PCI core);
// {"PegAspm": 0} devolve os valores de antes (placa primeiro). So com a RTX ligada (filhos no barramento). Nada no boot;
// a RTX parar/religar refaz o link (reaplicar). Registro "PegAspm": LNKCTL antes/depois e LNKSTA de cada um.
IOReturn G15Fan::pegAspm(UInt32 mode) {
    auto port = OSDynamicCast(IOPCIDevice, peg1);
    if (!port) return kIOReturnNotFound;
    if (rtxIdle) return kIOReturnNotReady;
    IOPCIDevice *dev[3] {port, nullptr, nullptr};
    OSDictionary *m = serviceMatching("IOPCIDevice");
    OSIterator *it = m ? getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        auto d = OSDynamicCast(IOPCIDevice, o);
        if (!d) continue;
        IORegistryEntry *par = d->getParentEntry(gIOServicePlane);   // PEG1 -> IOPCI2PCIBridge -> funcao da RTX
        if (par != peg1 && (!par || par->getParentEntry(gIOServicePlane) != peg1)) continue;
        UInt8 fn = d->getFunctionNumber();
        if (fn < 2 && !dev[1 + fn]) { d->retain(); dev[1 + fn] = d; }
    }
    OSSafeReleaseNULL(it);
    if (!dev[1]) return kIOReturnNotReady;
    UInt8 pe[3] {};
    for (int i = 0; i < 3; i++) if (dev[i] && (!dev[i]->findPCICapability(kIOPCIPCIExpressCapability, &pe[i]) || !pe[i])) dev[i] = nullptr;
    UInt16 before[3] {}, after[3] {}, sta[3] {};
    for (int i = 0; i < 3; i++) if (dev[i]) before[i] = dev[i]->configRead16(pe[i] + 0x10);
    // (17/11) modo | 0x10: liga tambem o LTR (DEVCTL2 bit 10) nas funcoes da RTX que o anunciam (DEVCAP2 bit 11); a porta
    // ja vem com LTR. O L1SS CTL1 (L1.1/L1.2, ASPM e PCI-PM) ja vem ligado pelo BIOS nas duas pontas; sem LTR o L1.2 nao entra.
    UInt32 dcap2 = dev[1] ? dev[1]->configRead32(pe[1] + 0x24) : 0;
    UInt16 dctl2b = dev[1] ? dev[1]->configRead16(pe[1] + 0x28) : 0, dctl2a = dctl2b;
    if ((mode & 0x10) && (dcap2 & (1u << 11))) {
        for (int i = 1; i < 3; i++) if (dev[i]) {
            UInt16 c2 = dev[i]->configRead16(pe[i] + 0x28);
            if (i == 1 && pegLtrOrig == 0xFFFF) pegLtrOrig = c2;
            dev[i]->configWrite16(pe[i] + 0x28, (UInt16)(c2 | 0x400));
        }
    } else if (!(mode & 0x10) && pegLtrOrig != 0xFFFF) {
        for (int i = 1; i < 3; i++) if (dev[i]) { UInt16 c2 = dev[i]->configRead16(pe[i] + 0x28); dev[i]->configWrite16(pe[i] + 0x28, (UInt16)((c2 & ~0x400) | (pegLtrOrig & 0x400))); }
        pegLtrOrig = 0xFFFF;
    }
    if (dev[1]) dctl2a = dev[1]->configRead16(pe[1] + 0x28);
    mode &= 3;
    auto wr = [&](int i) {
        if (!dev[i]) return;
        UInt16 v;
        if (mode) { if (pegAspmOrig[i] == 0xFFFF) pegAspmOrig[i] = before[i]; v = (UInt16)((before[i] & ~3u) | (mode & 3u)); }
        else { if (pegAspmOrig[i] == 0xFFFF) return; v = pegAspmOrig[i]; pegAspmOrig[i] = 0xFFFF; }
        dev[i]->configWrite16(pe[i] + 0x10, v);
    };
    if (mode) { wr(0); wr(1); wr(2); } else { wr(1); wr(2); wr(0); }
    IOSleep(50);
    for (int i = 0; i < 3; i++) if (dev[i]) { after[i] = dev[i]->configRead16(pe[i] + 0x10); sta[i] = dev[i]->configRead16(pe[i] + 0x12); }
    char b[260];
    snprintf(b, sizeof b, "modo %u; PEG1 0x%04x->0x%04x sta 0x%04x; 1:0:0 0x%04x->0x%04x sta 0x%04x; 1:0:1 0x%04x->0x%04x; RTX devcap2 0x%08x (ltr %u) devctl2 0x%04x->0x%04x",
             mode, before[0], after[0], sta[0], before[1], after[1], sta[1], before[2], after[2], dcap2, (dcap2 >> 11) & 1u, dctl2b, dctl2a);
    setProperty("PegAspm", b);
    LOG("PegAspm: %s", b);
    for (int i = 1; i < 3; i++) OSSafeReleaseNULL(dev[i]);
    return kIOReturnSuccess;
}

// (#87, 10/11) "DmiDump": so LEITURA. DMIBAR (registro 0x68 do host bridge 0:0:0, bit 0 = ligado, base nos bits 38:12)
// mapeado sem cache e copiado (4 KB, leituras de 32 bits) para "DmiRegs" (OSData); "DmiBar" = valor cru do 0x68.
// O tools/macos-pcielinks.c (dmi) procura a estrutura de link PCIe (LCAP/LCTL/LSTS) para ver o ASPM do DMI CPU<->PCH.
// (17/11, projeto GC6, docs/RTX-GC6.md) Teste MANUAL: avalia UMA funcao do _DSM da RTX (\_SB.PC00.PEG1.PEGP) quando
// pedido, para achar qual trava o macOS (avaliar JT/NVOP numa thread do G15PM travou o login). {"DsmProbe": N}:
// 0 = NVOP 0 (SUPPORT, constante), 1 = JT 0 (SUPPORT, constante), 2 = JT 1 (CAPS: CKNG le o ID da RTX pelo ECAM),
// 3 = NVOP 0x1A (OPTIMUSCAPS com entrada 0: CKNG + GPRF/OMPR/DGPS). Registro "DsmProbe": funcao, estado da RTX
// (RtxParked) e resposta. O LOG sai ANTES da chamada.
IOReturn G15Fan::dsmProbe(UInt32 which) {
    static const UInt8 jtG[16]   {0x51, 0xA3, 0xEC, 0xCB, 0x7B, 0x06, 0x24, 0x49, 0x9C, 0xBD, 0xB4, 0x6B, 0x00, 0xB8, 0x6F, 0x34};
    static const UInt8 nvopG[16] {0xF8, 0xD8, 0x86, 0xA4, 0xDA, 0x0B, 0x1B, 0x47, 0xA7, 0x2B, 0x60, 0x42, 0xA6, 0xB5, 0xBE, 0xE0};
    if (which > 3) return kIOReturnBadArgument;
    const bool jt = which == 1 || which == 2;
    const UInt32 fn = which == 0 ? 0 : which == 1 ? 0 : which == 2 ? 1 : 0x1A, rev = jt ? 0x200 : 0x100, in = 0;
    auto pegp = OSDynamicCast(IOACPIPlatformDevice, IORegistryEntry::fromPath("IOACPIPlane:/_SB/PC00/PEG1@10000/PEGP@0"));
    if (!pegp) { setProperty("DsmProbe", "sem PEGP no IOACPIPlane"); return kIOReturnNotFound; }
    LOG("DsmProbe: avaliando %s 0x%x (RTX %s) ...", jt ? "JT" : "NVOP", fn, rtxIdle ? "PARADA" : "ligada");
    IOSleep(200);
    OSObject *args[4] = {OSData::withBytes(jt ? jtG : nvopG, 16), OSNumber::withNumber(rev, 32), OSNumber::withNumber(fn, 32), OSData::withBytes(&in, 4)};
    OSObject *o = nullptr;
    IOReturn r = (args[0] && args[1] && args[2] && args[3]) ? pegp->evaluateObject("_DSM", &o, args, 4) : kIOReturnNoMemory;
    for (OSObject *x : args) OSSafeReleaseNULL(x);
    UInt32 w = 0; unsigned len = 0;
    if (auto d = OSDynamicCast(OSData, o)) { len = d->getLength(); if (len >= 4) memcpy(&w, d->getBytesNoCopy(), 4); }
    else if (auto n = OSDynamicCast(OSNumber, o)) { w = n->unsigned32BitValue(); len = 4; }
    OSSafeReleaseNULL(o); pegp->release();
    char b[160];
    snprintf(b, sizeof b, "%s 0x%x com a RTX %s: ret 0x%x, resposta 0x%08x (%u B)", jt ? "JT" : "NVOP", fn, rtxIdle ? "PARADA" : "ligada", r, w, len);
    setProperty("DsmProbe", b);
    LOG("DsmProbe: %s", b);
    return kIOReturnSuccess;
}

// (17/11) Mux de tela PS8461E (Advanced Optimus/DDS, docs/RTX-EGPU.md): SO LEITURA. Metodos do \_SB.PC00.PEG1.PEGP.LCD0
// (ssdt11): MXDS(0) = lado do painel (EC2F: 1 ou 2), MXDM(0) = modo (EC72 -> 1..4), MXID(0)/MXID(1) = id do chip.
// Arg 0 em todos: nenhum escreve no EC (os outros argumentos trocam o mux). Registro "MuxInfo".
IOReturn G15Fan::muxQuery() {
    auto lcd = OSDynamicCast(IOACPIPlatformDevice, IORegistryEntry::fromPath("IOACPIPlane:/_SB/PC00/PEG1@10000/PEGP@0/LCD0@8000a450"));
    if (!lcd) { setProperty("MuxInfo", "sem LCD0 no IOACPIPlane"); LOG("mux: sem LCD0"); return kIOReturnNotFound; }
    char b[256]; int n = 0;
    auto q = [&](const char *tag, const char *m, UInt32 arg) {
        OSObject *res = nullptr; auto a = OSNumber::withNumber(arg, 32); OSObject *params[1] = {a};
        IOReturn r = a ? lcd->evaluateObject(m, &res, params, 1) : kIOReturnNoMemory;
        auto num = OSDynamicCast(OSNumber, res);
        n += snprintf(b + n, sizeof b - n, "%s=0x%x/%llu ", tag, r, num ? num->unsigned64BitValue() : 0xFFFFFFFFull);
        OSSafeReleaseNULL(res); OSSafeReleaseNULL(a);
    };
    q("MXDS", "MXDS", 0); q("MXDM", "MXDM", 0); q("MXID0", "MXID", 0); q("MXID1", "MXID", 1);
    lcd->release();
    setProperty("MuxInfo", b);
    LOG("mux: %s", b);
    return kIOReturnSuccess;
}

// (17/11) Fase 2 do gmux (docs/GMUX-G15.md): {"MuxTest": N} (2..30 s; era 10 ate 05/12) troca o painel para a RTX (MXDS(0x11): EC3B =
// 0x11) e um thread_call devolve para a UHD depois de N s (MXDS(0x01): EC3B = 0x10), sem depender da tela. Le MXDS(0)
// antes, logo depois da troca e depois da volta. Registro "MuxTest". DNS (NVIDIA DDS): bit 4 = 1 dGPU, 0 iGPU.
static IOACPIPlatformDevice *muxLcd() {
    return OSDynamicCast(IOACPIPlatformDevice, IORegistryEntry::fromPath("IOACPIPlane:/_SB/PC00/PEG1@10000/PEGP@0/LCD0@8000a450"));
}
static UInt32 muxCall(IOACPIPlatformDevice *lcd, UInt32 arg, IOReturn *ret) {
    OSObject *res = nullptr; auto a = OSNumber::withNumber(arg, 32); OSObject *params[1] = {a};
    IOReturn r = a ? lcd->evaluateObject("MXDS", &res, params, 1) : kIOReturnNoMemory;
    auto n = OSDynamicCast(OSNumber, res); UInt32 v = n ? n->unsigned32BitValue() : 0xFFFFFFFF;
    OSSafeReleaseNULL(res); OSSafeReleaseNULL(a);
    if (ret) *ret = r;
    return v;
}
static thread_call_t gMuxBack = nullptr;
static G15Fan *gMuxOwner = nullptr;
static char gMuxLog[200];
static void muxBackFn(thread_call_param_t, thread_call_param_t) {
    auto lcd = muxLcd();
    if (!lcd) { LOG("mux: volta SEM LCD0"); return; }
    IOReturn r1, r2;
    UInt32 v = muxCall(lcd, 0x01, &r1);
    IOSleep(200);
    UInt32 st = muxCall(lcd, 0x00, &r2);
    lcd->release();
    size_t n = strlen(gMuxLog);
    snprintf(gMuxLog + n, sizeof gMuxLog - n, " volta=0x%x/%u depois=%u", r1, v, st);
    if (gMuxOwner) gMuxOwner->setProperty("MuxTest", gMuxLog);
    LOG("mux: %s", gMuxLog);
}

// (17/11) -g15muxrtx (docs/GMUX-G15.md): painel na RTX ja no boot, com o BIOS em Hybrid. MXDS(0x11) aqui, antes de o NVKMS
// enumerar (como o SSDT do PR #184 do NullMoth): a RTX ganha framebuffer para o 0x200 e a UHD mantem o seu FB0 vazio.
// Seguranca: se em 120 s nao houver nenhum NVRMNVDAFramebuffer registrado, devolve o painel a UHD (MXDS(0x01)).
// Registro "MuxBoot".
static void muxAuxProxy(int modo);
static bool muxAuxOn();
static thread_call_t gMuxBootCheck = nullptr;
static G15Fan *gMuxBootFan = nullptr;
static void muxBootCheckFn(thread_call_param_t, thread_call_param_t) {
    unsigned nfb = 0;
    auto m = IOService::serviceMatching("NVRMNVDAFramebuffer");
    auto it = m ? IOService::getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    while (it && it->getNextObject()) nfb++;
    OSSafeReleaseNULL(it);
    auto lcd = muxLcd();
    IOReturn r = kIOReturnSuccess; UInt32 st = 0xFFFFFFFF, back = 0xFFFFFFFF;
    if (lcd) {
        st = muxCall(lcd, 0x00, &r);
        if (!nfb) { back = muxCall(lcd, 0x01, &r); muxAuxProxy(1); IOSleep(200); st = muxCall(lcd, 0x00, &r); }
        lcd->release();
    }
    char b[160];
    snprintf(b, sizeof b, "120s: framebuffers NVIDIA=%u lado=%u %s", nfb, st, nfb ? "(fica na RTX)" : "VOLTOU para a UHD (seguranca)");
    if (gMuxBootFan) gMuxBootFan->setProperty("MuxBoot", b);
    LOG("mux boot: %s (volta 0x%x)", b, back);
}
// (07/12) Opcao A: com a tela preta nao da para olhar ao vivo; 5/15/40/100 s depois da troca do boot grava no log em
// arquivo o AGC (HybridMuxAgc), o proxy de AUX (G15AuxProxy) e a energia/PWM do painel pelo PCH (IgpuPanel, so leitura).
static thread_call_t gMuxDiag = nullptr;
static unsigned gMuxDiagN = 0;
static void muxDiagFn(thread_call_param_t, thread_call_param_t) {
    static const unsigned at[] = {5, 15, 40, 100};
    auto root = IORegistryEntry::getRegistryRoot();
    char b[300]; int n = 0;
    auto agc = root ? root->getProperty("HybridMuxAgc") : nullptr;
    if (auto s = OSDynamicCast(OSString, agc)) n = snprintf(b, sizeof b, "agc %s", s->getCStringNoCopy());
    else if (auto d = OSDynamicCast(OSData, agc)) n = snprintf(b, sizeof b, "agc %.*s", (int)d->getLength(), (const char *)d->getBytesNoCopy());
    else n = snprintf(b, sizeof b, "agc -");
    auto px = root ? OSDynamicCast(OSData, root->getProperty("G15AuxProxy")) : nullptr;
    if (px && px->getLength() >= 36 && n > 0 && n < (int)sizeof b) {
        auto v = (const uint32_t *)px->getBytesNoCopy();
        snprintf(b + n, sizeof b - n, " | proxy modo %u bytes %u edid %u lidas %u escritas %u faltas %u ult 0x%x edidserv %u hpd %u",
                 v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
    }
    LOG("mux diag +%us: %s", at[gMuxDiagN], b);
    // cada IOFramebuffer: tem tela (filho IODisplayConnect), modo do WindowServer (IOFBCurrentPixelCount), primary-display
    {
        char f[300]; int fn = 0; f[0] = 0;
        auto m = IOService::serviceMatching("IOFramebuffer");
        auto it = m ? IOService::getMatchingServices(m) : nullptr;
        OSSafeReleaseNULL(m);
        while (auto fb = it ? OSDynamicCast(IOService, it->getNextObject()) : nullptr) {
            bool tela = false;
            if (auto ci = fb->getChildIterator(gIOServicePlane)) {
                while (auto c = ci->getNextObject()) if (OSDynamicCast(IOService, c) && !strcmp(c->getMetaClass()->getClassName(), "IODisplayConnect")) tela = true;
                ci->release();
            }
            auto px = OSDynamicCast(OSNumber, fb->getProperty("IOFBCurrentPixelCount"));
            const char *cn = fb->getMetaClass()->getClassName();
            if (fn >= 0 && fn < (int)sizeof f)
                fn += snprintf(f + fn, sizeof f - fn, "%s@%s tela %d px %llu prim %d; ", strncmp(cn, "AppleIntel", 10) ? "NV" : "IG",
                               fb->getLocation() ? fb->getLocation() : "?", tela, px ? px->unsigned64BitValue() : 0ULL,
                               fb->getProperty("AAPL,primary-display") != nullptr);
        }
        OSSafeReleaseNULL(it);
        LOG("mux diag +%us fbs: %s", at[gMuxDiagN], f);
    }
    if (gMuxBootFan) gMuxBootFan->igpuPanel(0);
    if (++gMuxDiagN < 4) {
        uint64_t dl; clock_interval_to_deadline(at[gMuxDiagN] - at[gMuxDiagN - 1], kSecondScale, &dl);
        thread_call_enter_delayed(gMuxDiag, dl);
    }
}
static void muxBootStart(G15Fan *fan) {
    gMuxBootFan = fan;
    auto lcd = muxLcd();
    if (!lcd) { fan->setProperty("MuxBoot", "sem LCD0"); LOG("mux boot: sem LCD0"); return; }
    IOReturn r0, r1, r2;
    UInt32 antes = muxCall(lcd, 0x00, &r0);
    muxAuxProxy(2);                                    // WEX responde pelo painel antes de ele ir embora
    UInt32 v = muxCall(lcd, 0x11, &r1);
    IOSleep(100);
    UInt32 depois = muxCall(lcd, 0x00, &r2);
    lcd->release();
    char b[120];
    snprintf(b, sizeof b, "boot: antes=%u troca=0x%x/%u depois=%u", antes, r1, v, depois);
    fan->setProperty("MuxBoot", b);
    LOG("mux boot: %s", b);
    if (muxAuxOn() && !gMuxDiag) {
        gMuxDiag = thread_call_allocate(muxDiagFn, nullptr);
        if (gMuxDiag) { uint64_t dl; clock_interval_to_deadline(5, kSecondScale, &dl); thread_call_enter_delayed(gMuxDiag, dl); }
    }
    if (!gMuxBootCheck) gMuxBootCheck = thread_call_allocate(muxBootCheckFn, nullptr);
    if (gMuxBootCheck) { uint64_t dl; clock_interval_to_deadline(120, kSecondScale, &dl); thread_call_enter_delayed(gMuxBootCheck, dl); }
}

// (07/12) -g15muxrtx-tarde: a troca do boot espera o driver da NVIDIA. A UHD sobe com o painel (imagem continua do
// firmware ate o NVRM; FB0 da Intel com EDID/DPCD reais) e o G15PM, ao ver o NVRM carregar (antes do cache do MXDS e da
// enumeracao do NVKMS), manda {"MuxBootNow": 1}. Aqui: MXDS(0x11) como o boot antigo e, 50 ms depois, numa thread_call,
// hotplug 35 no WEX (FB0 da Intel offline, como a troca para a RTX do modo B). Registro "MuxBoot" / "MuxBootIntel".
static bool gMuxIntelPending = false;   // -g15muxrtx-tarde: FB0 da Intel ainda "com o painel"
static void muxBootLate(G15Fan *fan) {
    static volatile SInt32 once = 0;
    if (!OSCompareAndSwap(0, 1, &once)) return;
    muxBootStart(fan);
    // 07/12: o hotplug 35 no boot deu PANIC (invokeHotplugHandler -> metricsLog -> AGDC filtered_doDeviceAttribute com
    // estado nulo: o AGDC ainda nao estava pronto). O FB0 da Intel nem aparece para o WindowServer no boot; o hotplug 35
    // fica para a 1a troca para a UHD (muxRoute), com o sistema todo de pe.
    if (muxAuxOn()) { fan->setProperty("MuxBootIntel", "proxy de AUX: FB0 da Intel fica online"); return; }
    gMuxIntelPending = true;
    fan->setProperty("MuxBootIntel", "pendente: hotplug 35 antes da 1a troca para a UHD");
}

IOReturn G15Fan::muxTest(UInt32 secs) {
    if (secs < 2 || secs > 30) return kIOReturnBadArgument;
    if (!gMuxBack) gMuxBack = thread_call_allocate(muxBackFn, nullptr);
    if (!gMuxBack) return kIOReturnNoMemory;
    if (thread_call_isactive(gMuxBack)) return kIOReturnBusy;
    auto lcd = muxLcd();
    if (!lcd) return kIOReturnNotFound;
    gMuxOwner = this;
    IOReturn r0, r1, r2;
    UInt32 antes = muxCall(lcd, 0x00, &r0);
    // agenda a volta ANTES de trocar: se algo travar depois da troca, a volta ja esta marcada
    uint64_t dl; clock_interval_to_deadline(secs, kSecondScale, &dl);
    thread_call_enter_delayed(gMuxBack, dl);
    UInt32 v = muxCall(lcd, 0x11, &r1);
    IOSleep(200);
    UInt32 depois = muxCall(lcd, 0x00, &r2);
    lcd->release();
    snprintf(gMuxLog, sizeof gMuxLog, "%us: antes=%u troca=0x%x/%u na_rtx=%u", secs, antes, r1, v, depois);
    setProperty("MuxTest", gMuxLog);
    LOG("mux: %s (volta em %u s)", gMuxLog, secs);
    return r1;
}

// (05/12) gmux permanente: {"MuxSet": 1} painel na UHD (MXDS(0x01)), {"MuxSet": 2} na RTX (MXDS(0x11)), sem volta
// automatica; cancela uma volta do MuxTest pendente. A ordem com as placas (quem solta antes) fica no tools/macos-mux-troca.sh.
// Registro "MuxSet".
// (07/12) Esperas da troca em ms, ajustaveis sem reiniciar: {"MuxDelays": [a,b,c,d,e]} (root ou usuario da sessao).
// a: muxSet antes de reler o mux; uhd: b depois do nvrmfb_mux=1, c depois do hotplug 43 (antes do recover);
// rtx: d depois do mux, e depois do hotplug 35 (antes do nvrmfb_mux=0). Registro "MuxDelays"; tempos em "MuxRoute".
static UInt32 gMuxDelay[5] = {20, 50, 50, 50, 250};   // 07/12: afinado (UHD ~0,34 s, RTX ~0,97 s); RTX com menos de ~300 ms total piora
IOReturn G15Fan::muxSet(UInt32 lado) {
    if (lado != 1 && lado != 2) return kIOReturnBadArgument;
    if (gMuxBack) thread_call_cancel(gMuxBack);
    auto lcd = muxLcd();
    if (!lcd) return kIOReturnNotFound;
    IOReturn r0, r1, r2;
    UInt32 antes = muxCall(lcd, 0x00, &r0);
    UInt32 v = muxCall(lcd, lado == 2 ? 0x11 : 0x01, &r1);
    if (gMuxDelay[0]) IOSleep(gMuxDelay[0]);
    UInt32 depois = muxCall(lcd, 0x00, &r2);
    lcd->release();
    char b[120];
    snprintf(b, sizeof b, "%s: antes=%u troca=0x%x/%u depois=%u", lado == 2 ? "rtx" : "uhd", antes, r1, v, depois);
    setProperty("MuxSet", b);
    LOG("mux: %s", b);
    return r1;
}

// (06/12) gmux pelo AGC: {"MuxRoute": 1|2} faz a troca inteira na ordem do tools/macos-mux-troca.sh (quem perde o
// painel solta, depois a outra assume), dentro do kernel. Quem chama e a HybridMux (boot-arg hmux-route=G15Fan) quando
// o AppleMuxControl2 pede a troca; bloqueia ~1 s (a HybridMux chama numa thread_call). Registro "MuxRoute".
// O XNU recusa (EPERM) escrita de dentro do kernel em sysctl sem CTLFLAG_KERN; os debug.* do WEX e do NVRMFB nao
// tem. Liga o CTLFLAG_KERN no no' (lista exportada sysctl__debug_children) antes de escrever.
extern struct sysctl_oid_list sysctl__debug_children;
extern struct sysctl_oid_list sysctl__children;
static char gSysDiag[200];
static struct sysctl_oid *muxOidIn(struct sysctl_oid_list *l, const char *leaf, unsigned *cnt) {
    struct sysctl_oid *o;
    SLIST_FOREACH(o, l, oid_link) { (*cnt)++; if (o->oid_name && !strcmp(o->oid_name, leaf)) return o; }
    return nullptr;
}
static int muxSysctl(const char *n, int v) {
    const char *leaf = n + sizeof("debug.") - 1;
    unsigned c1 = 0, c2 = 0;
    struct sysctl_oid *o = muxOidIn(&sysctl__debug_children, leaf, &c1);
    if (!o) {   // 2o caminho: raiz -> no' "debug" -> filhos
        unsigned cr = 0;
        if (auto dbg = muxOidIn(&sysctl__children, "debug", &cr)) o = muxOidIn((struct sysctl_oid_list *)dbg->oid_arg1, leaf, &c2);
    }
    size_t l = strlen(gSysDiag);
    if (l < sizeof gSysDiag - 40)
        snprintf(gSysDiag + l, sizeof gSysDiag - l, "%s:%u/%u/%s/%x ", leaf, c1, c2, o ? "ok" : "nao", o ? o->oid_kind : 0);
    if (o) o->oid_kind |= CTLFLAG_KERN;   // os do WEX 39c7545 / NVRMFB 9835de28 ja vem com CTLFLAG_KERN
    return sysctlbyname(n, nullptr, nullptr, &v, sizeof v);
}
// (07/12) Opcao A: com -wex-g15-auxproxy o WEX responde o AUX/EDID/HPD da porta 0 pelo painel enquanto ele esta na
// RTX (debug.g15edp_auxproxy=2) e o FB0 da Intel continua online para o displaypolicyd/AGC. 2 antes de levar o painel
// para a RTX, 1 assim que ele volta para a UHD. Registro "MuxAuxProxy".
static bool muxAuxOn() { char b[4]; return PE_parse_boot_argn("-wex-g15-auxproxy", b, sizeof b); }
static void muxAuxProxy(int modo) {
    if (!muxAuxOn()) return;
    int e = muxSysctl("debug.g15edp_auxproxy", modo);
    char b[48]; snprintf(b, sizeof b, "modo %d: %d", modo, e);
    if (gMuxBootFan) gMuxBootFan->setProperty("MuxAuxProxy", b);
    LOG("mux: proxy de AUX %s", b);
}
// (07/12) Brilho: o AGDCBacklightControl (handler de "brightness" no PNLF) so' atende a tela cujo FB tem
// "AAPL,primary-display"; quem poe/tira e' o AGC na troca dele (AppleMuxControl2 0xcdfc: no FB da placa atual,
// junto do "ActiveGPU"). No modo B o AGC fica achando que a RTX esta ativa -> UHD sem brilho. Movemos a marca nos.
// UHD = AppleIntelFramebuffer@0; RTX = FB nao-Intel que tinha a marca (guardado), senao o 1o NVRMNVDAFramebuffer.
static IOService *gEgFb = nullptr;
static int muxPrimary(UInt32 lado) {
    IOService *ig = nullptr, *eg = nullptr;
    OSDictionary *m = IOService::serviceMatching("IOFramebuffer");
    OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        auto fb = OSDynamicCast(IOService, o);
        if (!fb) continue;
        bool intel = !strcmp(fb->getMetaClass()->getClassName(), "AppleIntelFramebuffer");
        if (intel) { const char *loc = fb->getLocation(); if (!ig && loc && !strcmp(loc, "0")) ig = fb; }
        else if (fb->getProperty("AAPL,primary-display")) { if (gEgFb != fb) { OSSafeReleaseNULL(gEgFb); gEgFb = fb; fb->retain(); } }
        else if (!eg && !strcmp(fb->getMetaClass()->getClassName(), "NVRMNVDAFramebuffer")) eg = fb;
    }
    if (gEgFb) eg = gEgFb;
    int res = (ig ? 1 : 0) | (eg ? 2 : 0);
    IOService *on = lado == 1 ? ig : eg, *off = lado == 1 ? eg : ig;
    if (on && off) {
        UInt32 zero = 0;
        off->removeProperty("AAPL,primary-display");
        on->setProperty("AAPL,primary-display", &zero, sizeof zero);
        res |= 4;
    }
    OSSafeReleaseNULL(it);
    return res;   // 7 = os dois achados e marca movida
}
static void muxBootIntelDo() {
    gSysDiag[0] = 0;
    int e = muxSysctl("debug.g15edp_hotplug", 35);
    IOSleep(50);
    char b[260]; snprintf(b, sizeof b, "hotplug 35 na 1a troca para a UHD: %d | %s", e, gSysDiag);
    if (gMuxBootFan) gMuxBootFan->setProperty("MuxBootIntel", b);
    LOG("mux boot: %s", b);
    gMuxIntelPending = false;
}
IOReturn G15Fan::muxRoute(UInt32 lado) {
    if (lado != 1 && lado != 2) return kIOReturnBadArgument;
    if (!gMuxBootFan) gMuxBootFan = this;
    int e0 = 0, e1 = 0, e2 = 0, e3 = 0;
    IOReturn r;
    gSysDiag[0] = 0;
    int pd = muxPrimary(lado);                         // antes do hotplug: a tela nova ja nasce com brilho
    uint64_t t0 = mach_absolute_time();
    UInt32 t[5] = {};
    auto ms = [&]() { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns); return (UInt32)(ns / 1000000); };
    if (lado == 1 && gMuxIntelPending) muxBootIntelDo();
    if (lado == 1) {                                   // uhd
        e0 = muxSysctl("debug.g15edp_hotplug", 256);   // plano sem forcar Y (boot com -yTileDisable)
        r = muxSet(1); t[0] = ms(); muxAuxProxy(1);
        e1 = muxSysctl("debug.nvrmfb_mux", 1); t[1] = ms(); if (gMuxDelay[1]) IOSleep(gMuxDelay[1]);
        e2 = muxSysctl("debug.g15edp_hotplug", 43); t[2] = ms(); if (gMuxDelay[2]) IOSleep(gMuxDelay[2]);
        e3 = muxSysctl("debug.g15edp_recover", 2); t[3] = ms();
    } else {                                           // rtx
        muxAuxProxy(2);
        r = muxSet(2); t[0] = ms(); if (gMuxDelay[3]) IOSleep(gMuxDelay[3]);
        // opcao A (proxy de AUX): o FB0 da Intel fica online pelo proxy; o hotplug 35 o derrubaria e o AGC deixaria de ver a UHD
        if (!muxAuxOn()) { e2 = muxSysctl("debug.g15edp_hotplug", 35); if (gMuxDelay[4]) IOSleep(gMuxDelay[4]); }
        t[2] = ms();
        e1 = muxSysctl("debug.nvrmfb_mux", 0); t[1] = ms();
    }
    t[4] = ms();
    char b[160];
    snprintf(b, sizeof b, "%s: mux 0x%x sysctl %d/%d/%d/%d primary %d | ms mux %u nvrmfb %u hotplug %u recover %u fim %u",
             lado == 2 ? "rtx" : "uhd", r, e0, e1, e2, e3, pd, t[0], t[1], t[2], t[3], t[4]);
    setProperty("MuxRoute", b);
    setProperty("MuxRouteSysctl", gSysDiag);
    LOG("mux route: %s | %s", b, gSysDiag);
    return r;
}

// (17/11) gmux: com o painel na RTX pelo mux, quem acende a energia e a luz de fundo do eDP no modo Hybrid e o PCH
// (lado Intel). A UHD subiu sem o painel (-g15muxrtx) e nao acendeu: imagem da RTX visivel so com lanterna.
// {"IgpuPanel": 1} SO LEITURA: PP_STATUS 0xC7200, PP_CONTROL 0xC7204, PWM do PCH (CNP+, como o i915: CTL 0xC8250 bit 31,
// FREQ 0xC8254, DUTY 0xC8258). {"IgpuPanelOn": N} (1..100): SO LIGA bits: PP_CONTROL |= 0x5 (energia + luz de fundo),
// DUTY = FREQ*N/100 se FREQ != 0, CTL |= bit 31. Registro "IgpuPanel".
IOReturn G15Fan::igpuPanel(int onPct) {
    OSDictionary *m = serviceMatching("IOPCIDevice");
    OSIterator *it = m ? getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    IOPCIDevice *gpu = nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        auto dev = OSDynamicCast(IOPCIDevice, o);
        auto dbg = dev ? OSDynamicCast(OSString, dev->getProperty("pcidebug")) : nullptr;
        if (dbg && dbg->isEqualTo("0:2:0")) { gpu = dev; gpu->retain(); break; }
    }
    OSSafeReleaseNULL(it);
    if (!gpu) { setProperty("IgpuPanel", "sem 0:2:0"); return kIOReturnNotFound; }
    if ((gpu->configRead16(kIOPCIConfigVendorID)) != 0x8086) { gpu->release(); return kIOReturnNotPermitted; }
    IOMemoryMap *map = gpu->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!map || map->getLength() < 0xC9000) { OSSafeReleaseNULL(map); gpu->release(); setProperty("IgpuPanel", "sem BAR0"); return kIOReturnNoMemory; }
    volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    auto rd = [&](uint32_t a) { return r[a / 4]; };
    auto wr = [&](uint32_t a, uint32_t v) { r[a / 4] = v; (void)r[a / 4]; };
    uint32_t pps = rd(0xC7200), ppc = rd(0xC7204), ctl = rd(0xC8250), freq = rd(0xC8254), duty = rd(0xC8258);
    char b[220];
    int n = snprintf(b, sizeof b, "antes: PP_STATUS 0x%08x PP_CONTROL 0x%08x PWM CTL 0x%08x FREQ 0x%08x DUTY 0x%08x", pps, ppc, ctl, freq, duty);
    if (onPct > 0) {
        if (onPct > 100) onPct = 100;
        wr(0xC7204, ppc | 0x5);
        if (freq) wr(0xC8258, (uint32_t)((uint64_t)freq * (uint32_t)onPct / 100));
        wr(0xC8250, ctl | 0x80000000u);
        IOSleep(300);
        pps = rd(0xC7200); ppc = rd(0xC7204); ctl = rd(0xC8250); freq = rd(0xC8254); duty = rd(0xC8258);
        snprintf(b + n, sizeof b - n, " | depois(%d%%): PP_STATUS 0x%08x PP_CONTROL 0x%08x CTL 0x%08x DUTY 0x%08x", onPct, pps, ppc, ctl, duty);
    }
    map->release(); gpu->release();
    setProperty("IgpuPanel", b);
    LOG("igpu painel: %s", b);
    return kIOReturnSuccess;
}

IOReturn G15Fan::dmiDump() {
    OSDictionary *m = serviceMatching("IOPCIDevice");
    OSIterator *it = m ? getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    IOPCIDevice *mc = nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        auto dev = OSDynamicCast(IOPCIDevice, o);
        auto dbg = dev ? OSDynamicCast(OSString, dev->getProperty("pcidebug")) : nullptr;
        if (dbg && dbg->isEqualTo("0:0:0")) { mc = dev; mc->retain(); break; }
    }
    OSSafeReleaseNULL(it);
    if (!mc) return kIOReturnNotFound;
    uint64_t raw = mc->configRead32((UInt8)0x68) | ((uint64_t)mc->configRead32((UInt8)0x6C) << 32);
    mc->release();
    setProperty("DmiBar", raw, 64);
    if (!(raw & 1)) return kIOReturnNotReady;
    IOPhysicalAddress base = (IOPhysicalAddress)(raw & 0x7FFFFFF000ULL);
    // so a janela FED00000-FEDFFFFF, onde a BIOS deste G15 poe os BARs do host (PDRC._CRS: GMHB/GDMB/GEPB);
    // fora disso pode nao ser o DMI deste chip, e nao le nada
    if (base < 0xFED00000ULL || base > 0xFEDFF000ULL) return kIOReturnNotPermitted;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(base, 0x1000, kIODirectionIn);
    IOMemoryMap *map = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    IOReturn ret = kIOReturnNoMemory;
    if (map) {
        uint32_t buf[0x400];
        volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        for (int i = 0; i < 0x400; i++) buf[i] = r[i];
        OSData *dt = OSData::withBytes(buf, sizeof buf);
        if (dt) { setProperty("DmiRegs", dt); dt->release(); ret = kIOReturnSuccess; }
        map->release();
    }
    OSSafeReleaseNULL(md);
    LOG("DmiDump: DMIBAR 0x%llx -> 0x%x", raw, ret);
    return ret;
}

// (#87, 10/11) "PmcDump": so LEITURA do PMC do PCH, os mesmos registradores que o intel_pmc_core do Linux le no
// RPL-HX (adl_reg_map: INTEL_RAPTORLAKE/_S -> adl_pmc_dev). Base 0xFE000000 = contador SLP_S0 da LPIT deste G15
// (0xFE001098) - ADL_PMC_SLP_S0_RES_COUNTER_OFFSET 0x1098. Le so os offsets da lista (LTR por IP 0x1B50-0x1C08,
// LTR_IGNORE 0x1B0C, PM_CFG 0x1818, SLP_S0 0x1098, PPFEAR 0x1D90-0x1D97). "PmcRegs" = OSData de pares {offset, valor}.
IOReturn G15Fan::pmcDump() {
    static const uint16_t offs[] = {0x1098, 0x1818, 0x1B0C, 0x1B50, 0x1B54, 0x1B60, 0x1B64, 0x1B68, 0x1B6C, 0x1B70,
        0x1B74, 0x1B78, 0x1B7C, 0x1B80, 0x1B84, 0x1B8C, 0x1B90, 0x1B94, 0x1B98, 0x1B9C, 0x1BA0, 0x1BA4, 0x1BF0,
        0x1BF4, 0x1BF8, 0x1BFC, 0x1C00, 0x1C04, 0x1C08, 0x1D90, 0x1D94};
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(0xFE000000, 0x2000, kIODirectionIn);
    IOMemoryMap *map = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    IOReturn ret = kIOReturnNoMemory;
    if (map) {
        uint32_t buf[2 * (sizeof offs / sizeof offs[0])];
        volatile uint8_t *b = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
            buf[2 * i] = offs[i];
            buf[2 * i + 1] = *reinterpret_cast<volatile uint32_t *>(b + offs[i]);
        }
        OSData *dt = OSData::withBytes(buf, sizeof buf);
        if (dt) { setProperty("PmcRegs", dt); dt->release(); ret = kIOReturnSuccess; }
        map->release();
    }
    OSSafeReleaseNULL(md);
    return ret;
}

// (#87, 10/11) Teste MANUAL: grava o LTR_IGNORE do PMC (0xFE000000 + 0x1B0C), o mesmo que o debugfs ltr_ignore do
// Linux (pmc_core_send_ltr_ignore: bit = indice da IP na lista ltr_show do adl; XHCI 4, SOUTHPORT_G 23; max 23).
// {"PmcLtrIgnore": mascara}; 0 volta ao original (0 no boot). Nao fica gravado: o reinicio zera. Depois relê (PmcRegs).
IOReturn G15Fan::pmcLtrIgnore(uint32_t mask) {
    if (mask & ~0x00FFFFFFu) return kIOReturnBadArgument;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(0xFE000000, 0x2000, kIODirectionInOut);
    IOMemoryMap *map = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    IOReturn ret = kIOReturnNoMemory;
    if (map) {
        volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + 0x1B0C);
        uint32_t before = *r;
        *r = mask;
        uint32_t after = *r;
        LOG("LTR_IGNORE 0x%08x -> 0x%08x (pedido 0x%08x)", before, after, mask);
        map->release();
        ret = kIOReturnSuccess;
    }
    OSSafeReleaseNULL(md);
    if (ret == kIOReturnSuccess) pmcDump();
    return ret;
}

IOReturn G15Fan::setProperties(OSObject *props) {
    auto d = OSDynamicCast(OSDictionary, props);
    if (!d) return kIOReturnBadArgument;
    bool write = d->getObject("FanBoost") || d->getObject("Profile") || d->getObject("GMode") || d->getObject("KbdTimeout");
    // escrita: usuario da sessao grafica (o agente g15kbd) ou root. kIOClientPrivilegeAdministrator sozinho so aceita root.
    if (write && IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
        IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (d->getObject("PcieLinks")) { publishPcieLinks(); return kIOReturnSuccess; }   // so leitura (#87)
    if (auto n = OSDynamicCast(OSNumber, d->getObject("DsmProbe"))) {   // teste GC6: root ou usuario da sessao
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return dsmProbe(n->unsigned32BitValue());
    }
    if (d->getObject("MuxQuery")) return muxQuery();                                 // so leitura (mux PS8461E)
    if (d->getObject("IgpuPanel")) return igpuPanel(0);                              // so leitura (painel/PWM do PCH)
    if (auto n = OSDynamicCast(OSNumber, d->getObject("IgpuPanelOn"))) {   // gmux: acende o painel pelo PCH; root ou sessao
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return igpuPanel((int)n->unsigned32BitValue());
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("MuxTest"))) {   // fase 2 do gmux: root ou usuario da sessao
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return muxTest(n->unsigned32BitValue());
    }
    if (d->getObject("MuxBootNow")) {   // so do kernel (G15PM, carga do NVRM) e so com -g15muxrtx-tarde
        char b[4];
        if (current_task() != kernel_task) return kIOReturnNotPrivileged;
        if (!PE_parse_boot_argn("-g15muxrtx-tarde", b, sizeof b)) return kIOReturnUnsupported;
        muxBootLate(this);
        return kIOReturnSuccess;
    }
    if (auto a = OSDynamicCast(OSArray, d->getObject("MuxDelays"))) {   // esperas da troca (ms), ver gMuxDelay
        if (current_task() != kernel_task &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        for (unsigned i = 0; i < 5 && i < a->getCount(); i++)
            if (auto n = OSDynamicCast(OSNumber, a->getObject(i))) gMuxDelay[i] = n->unsigned32BitValue() > 3000 ? 3000 : n->unsigned32BitValue();
        char b[80];
        snprintf(b, sizeof b, "%u %u %u %u %u", gMuxDelay[0], gMuxDelay[1], gMuxDelay[2], gMuxDelay[3], gMuxDelay[4]);
        setProperty("MuxDelays", b);
        return kIOReturnSuccess;
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("MuxRoute"))) {   // troca inteira: kernel (HybridMux), root ou usuario da sessao (G15.app)
        if (current_task() != kernel_task &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return muxRoute(n->unsigned32BitValue());
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("MuxSet"))) {   // gmux permanente: root ou usuario da sessao
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return muxSet(n->unsigned32BitValue());
    }
    if (d->getObject("DmiDump")) return dmiDump();                                   // so leitura (#87)
    if (d->getObject("PmcDump")) return pmcDump();                                   // so leitura (#87)
    if (auto n = OSDynamicCast(OSNumber, d->getObject("PmcLtrIgnore"))) {   // teste #87: root ou usuario da sessao
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return pmcLtrIgnore(n->unsigned32BitValue());
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("PegLinkDisable"))) {   // teste #87: root ou usuario da sessao
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return pegLinkDisable(n->unsigned32BitValue() != 0);
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("PegAspm"))) {   // teste do ASPM L1 da RTX: root ou usuario da sessao
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return pegAspm(n->unsigned32BitValue());
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("RtxPm"))) {   // root ou o usuario da sessao grafica (G15.app)
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return rtxPm(n->unsigned32BitValue());
    }
    // #87 (14/11): {"BtReset": 0} prende o Bluetooth em reset (\_SB.BTRK(Zero) pelo SSDT-BTRK: o BT sai do USB);
    // 1 solta (volta a enumerar). Publica "BtReset" = GBTR (1 solto, 0 em reset). So com o SSDT-BTRK carregado.
    if (auto n = OSDynamicCast(OSNumber, d->getObject("BtReset"))) {
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
            IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        if (!acpi) return kIOReturnNotReady;
        IOReturn r = acpi->evaluateObject(n->unsigned32BitValue() ? "BTON" : "BTOF");
        UInt32 st = 0xFF;
        acpi->evaluateInteger("BTST", &st);
        setProperty("BtReset", st, 32);
        LOG("BtReset %u -> 0x%x (GBTR %u)", n->unsigned32BitValue(), r, st);
        return r;
    }
    IOReturn ret = kIOReturnSuccess;
    IOLockLock(lock);
    if (auto n = OSDynamicCast(OSNumber, d->getObject("FanBoost"))) {
        uint32_t v = n->unsigned32BitValue();
        if (v > 100) ret = kIOReturnBadArgument;
        else for (int i = 0; i < nfans; i++)
            if (!wmax(0x15, 0x02, fans[i], (uint8_t)v, nullptr)) ret = kIOReturnError;
        LOG("boost %u%% (%s)", v, ret == kIOReturnSuccess ? "ok" : "erro");
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("Profile"))) {
        uint32_t p = n->unsigned32BitValue(); bool known = p == GMODE;
        for (int i = 0; i < nprofiles; i++) known |= profiles[i] == p;
        if (!known) { LOG("perfil 0x%02x nao anunciado", p); ret = kIOReturnBadArgument; }
        else if (!activate((uint8_t)p)) ret = kIOReturnError;
    }
    if (auto b = OSDynamicCast(OSBoolean, d->getObject("GMode"))) {
        uint8_t back = lastProfile ? lastProfile : (nprofiles ? profiles[0] : 0);
        if (!activate(b->isTrue() ? GMODE : back)) ret = kIOReturnError;
    }
    if (auto n = OSDynamicCast(OSNumber, d->getObject("KbdTimeout"))) {
        if (!kbdTimeoutWrite(n->unsigned32BitValue())) ret = kIOReturnError;
    }
    refresh();                                         // tambem atende {"Refresh": ...}
    IOLockUnlock(lock);
    return ret;
}
