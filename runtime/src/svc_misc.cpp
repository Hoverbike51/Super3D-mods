// Small services that only need to answer "yes, fine": parental controls, add-on content, logging, power.
#include <cstdlib>
#include <cstring>
#include <memory>
#include "ipc.h"

namespace nx {

namespace {

std::shared_ptr<Service> make(const char* name, std::function<void(Service&)> setup = {}) {
    auto s = std::make_shared<Service>(name);
    if (setup) setup(*s);
    return s;
}

std::shared_ptr<Service> parental_control() {
    return make("IParentalControlService", [](Service& s) {
        s.cmds[1403] = [](IpcCtx& c) { c.push<uint8_t>(0); return 0u; };  // IsRestrictionEnabled
        s.cmds[1001] = [](IpcCtx&) { return 0u; };                          // CheckFreeCommunicationPermission
    });
}

void pctl(Service& s) {
    s.cmds[0] = [](IpcCtx& c) { c.push_object(parental_control()); return 0u; };  // CreateService
    s.cmds[1] = [](IpcCtx& c) { c.push_object(parental_control()); return 0u; };  // CreateServiceWithoutInitialize
}

ServiceRegistrar r_pctl("pctl", [] { return make("pctl", pctl); });
ServiceRegistrar r_pctl_s("pctl:s", [] { return make("pctl:s", pctl); });
ServiceRegistrar r_pctl_a("pctl:a", [] { return make("pctl:a", pctl); });
ServiceRegistrar r_pctl_r("pctl:r", [] { return make("pctl:r", pctl); });

ServiceRegistrar r_lm("lm", [] {
    return make("lm", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(make("ILogger")); return 0u; };  // OpenLogger
    });
});

ServiceRegistrar r_apm("apm", [] {
    return make("apm", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(make("ISession")); return 0u; };  // OpenSession
        s.cmds[1] = [](IpcCtx& c) {  // GetPerformanceMode: boost (docked), normal with NX_HANDHELD (svc_am.cpp)
            c.push<uint32_t>(std::getenv("NX_HANDHELD") ? 0 : 1);
            return 0u;
        };
    });
});

ServiceRegistrar r_aoc("aoc:u", [] {
    return make("aoc:u", [](Service& s) {
        s.cmds[2] = [](IpcCtx& c) { c.push<uint32_t>(0); return 0u; };  // CountAddOnContent (old)
        s.cmds[3] = [](IpcCtx& c) { c.push<uint32_t>(0); return 0u; };  // ListAddOnContent (old)
        s.cmds[7] = [](IpcCtx& c) { c.push<uint32_t>(0); return 0u; };
        s.cmds[8] = [](IpcCtx& c) {                                       // GetAddOnContentListChangedEvent
            auto e = std::make_shared<KEvent>();
            e->state = std::make_shared<EventState>();
            c.out_copy.push_back(handle_add(e));
            return 0u;
        };
    });
});

std::shared_ptr<Service> make_ldn_user_service() {
    auto state = std::make_shared<uint32_t>(0);
    auto ev = std::make_shared<KEvent>();
    ev->state = std::make_shared<EventState>();
    return make("IUserLocalCommunicationService", [state, ev](Service& s) {
        s.cmds[0] = [state](IpcCtx& c) {  // GetState
            c.push<uint32_t>(*state);
            return 0u;
        };
        s.cmds[1] = [](IpcCtx& c) {  // GetNetworkInfo
            Buffer out = c.out_buf(0);
            if (out.addr && out.size) std::memset(reinterpret_cast<void*>(out.addr), 0, out.size);
            return 0u;
        };
        s.cmds[2] = [](IpcCtx& c) {  // GetIpv4Address
            c.push<uint32_t>(0);
            c.push<uint32_t>(0);
            return 0u;
        };
        s.cmds[3] = [](IpcCtx& c) {  // GetDisconnectReason
            c.push<uint16_t>(0);
            return 0u;
        };
        s.cmds[4] = [](IpcCtx& c) {  // GetSecurityParameter
            for (int i = 0; i < 8; ++i) c.push<uint32_t>(0);
            return 0u;
        };
        s.cmds[5] = [](IpcCtx& c) {  // GetNetworkConfig
            for (int i = 0; i < 8; ++i) c.push<uint32_t>(0);
            return 0u;
        };
        s.cmds[100] = [ev](IpcCtx& c) {  // AttachStateChangeEvent
            c.out_copy.push_back(handle_add(ev));
            return 0u;
        };
        s.cmds[102] = [](IpcCtx& c) {  // Scan
            c.push<int32_t>(0);
            return 0u;
        };
        s.cmds[103] = [](IpcCtx& c) {  // ScanPrivate
            c.push<int32_t>(0);
            return 0u;
        };
        s.cmds[400] = [state](IpcCtx&) {  // Initialize
            *state = 1;
            return 0u;
        };
        s.cmds[401] = [state](IpcCtx&) {  // Finalize
            *state = 0;
            return 0u;
        };
        s.cmds[402] = [state](IpcCtx&) {  // Initialize2
            *state = 1;
            return 0u;
        };
    });
}

ServiceRegistrar r_ldn_u("ldn:u", [] {
    return make("ldn:u", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) {  // CreateUserLocalCommunicationService
            c.push_object(make_ldn_user_service());
            return 0u;
        };
    });
});

}  // namespace

}  // namespace nx
