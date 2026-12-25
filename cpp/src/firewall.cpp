#include "firewall.h"
#include <netfw.h>
#include <atlbase.h>

namespace FirewallRules {
namespace {

constexpr wchar_t kRuleNameIn[]  = L"openFences - bloquer entrant";
constexpr wchar_t kRuleNameOut[] = L"openFences - bloquer sortant";
constexpr wchar_t kRuleGroup[]   = L"openFences";
constexpr wchar_t kRuleDescIn[]  =
    L"Bloque tout trafic entrant vers openFences (règle créée automatiquement par openFences).";
constexpr wchar_t kRuleDescOut[] =
    L"Bloque tout trafic sortant depuis openFences (règle créée automatiquement par openFences).";

struct RuleSpec {
    const wchar_t* name;
    const wchar_t* description;
    NET_FW_RULE_DIRECTION direction;
};

const RuleSpec kRules[] = {
    { kRuleNameIn,  kRuleDescIn,  NET_FW_RULE_DIR_IN  },
    { kRuleNameOut, kRuleDescOut, NET_FW_RULE_DIR_OUT },
};

constexpr long kAllThreeProfiles =
    NET_FW_PROFILE2_DOMAIN | NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC;

HRESULT GetRules(CComPtr<INetFwRules>& rules) {
    CComPtr<INetFwPolicy2> policy;
    HRESULT hr = CoCreateInstance(CLSID_NetFwPolicy2, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&policy));
    if (FAILED(hr) || !policy) return FAILED(hr) ? hr : E_FAIL;
    return policy->get_Rules(&rules);
}

bool IsWildcard(const CComBSTR& value, bool emptyAllowed) {
    if (value.Length() == 0) return emptyAllowed;
    return wcscmp(value, L"*") == 0;
}

bool RuleMatches(INetFwRules* rules, const RuleSpec& spec, const std::wstring& exePath) {
    CComPtr<INetFwRule> rule;
    CComBSTR name(spec.name);
    if (FAILED(rules->Item(name, &rule)) || !rule) return false;

    CComBSTR app;
    if (FAILED(rule->get_ApplicationName(&app)) || !app) return false;
    if (_wcsicmp(app, exePath.c_str()) != 0) return false;

    NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
    if (FAILED(rule->get_Action(&action)) || action != NET_FW_ACTION_BLOCK) return false;

    NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_IN;
    if (FAILED(rule->get_Direction(&dir)) || dir != spec.direction) return false;

    VARIANT_BOOL enabled = VARIANT_FALSE;
    if (FAILED(rule->get_Enabled(&enabled)) || enabled != VARIANT_TRUE) return false;

    long profiles = 0;
    if (FAILED(rule->get_Profiles(&profiles))) return false;
    if ((profiles & kAllThreeProfiles) != kAllThreeProfiles) return false;

    long protocol = 0;
    if (FAILED(rule->get_Protocol(&protocol))) return false;
    if (protocol != NET_FW_IP_PROTOCOL_ANY) return false;

    CComBSTR serviceName, icmpTypes;
    if (FAILED(rule->get_ServiceName(&serviceName)) ||
        FAILED(rule->get_IcmpTypesAndCodes(&icmpTypes)) ||
        serviceName.Length() || icmpTypes.Length())
        return false;
    VARIANT interfaces;
    VariantInit(&interfaces);
    HRESULT interfacesHr = rule->get_Interfaces(&interfaces);
    const bool anyInterface = SUCCEEDED(interfacesHr) &&
        (interfaces.vt == VT_EMPTY || interfaces.vt == VT_NULL ||
         (interfaces.vt == VT_BSTR &&
          (!interfaces.bstrVal || interfaces.bstrVal[0] == L'\0')));
    VariantClear(&interfaces);
    if (!anyInterface) return false;

    CComBSTR localAddresses, remoteAddresses, localPorts, remotePorts, interfaceTypes;
    if (FAILED(rule->get_LocalAddresses(&localAddresses)) ||
        FAILED(rule->get_RemoteAddresses(&remoteAddresses)) ||
        FAILED(rule->get_LocalPorts(&localPorts)) ||
        FAILED(rule->get_RemotePorts(&remotePorts)) ||
        FAILED(rule->get_InterfaceTypes(&interfaceTypes)))
        return false;
    if (!IsWildcard(localAddresses, false) || !IsWildcard(remoteAddresses, false) ||
        !IsWildcard(localPorts, true) || !IsWildcard(remotePorts, true) ||
        _wcsicmp(interfaceTypes, L"All") != 0)
        return false;

    CComPtr<INetFwRule3> rule3;
    if (FAILED(rule->QueryInterface(IID_PPV_ARGS(&rule3))) || !rule3) return false;
    CComBSTR localUsers, remoteUsers, remoteMachines, localOwner, appPackage;
    if (FAILED(rule3->get_LocalUserAuthorizedList(&localUsers)) ||
        FAILED(rule3->get_RemoteUserAuthorizedList(&remoteUsers)) ||
        FAILED(rule3->get_RemoteMachineAuthorizedList(&remoteMachines)) ||
        FAILED(rule3->get_LocalUserOwner(&localOwner)) ||
        FAILED(rule3->get_LocalAppPackageId(&appPackage)))
        return false;
    if (localUsers.Length() || remoteUsers.Length() ||
        remoteMachines.Length() || localOwner.Length() || appPackage.Length())
        return false;

    long secureFlags = 0;
    return SUCCEEDED(rule3->get_SecureFlags(&secureFlags)) && secureFlags == 0;
}

HRESULT ConfigureRule(INetFwRule* rule, const RuleSpec& spec, const std::wstring& exePath) {
    CComPtr<INetFwRule3> rule3;
    HRESULT hr = rule->QueryInterface(IID_PPV_ARGS(&rule3));
    if (FAILED(hr) || !rule3) return FAILED(hr) ? hr : E_NOINTERFACE;
    hr = rule->put_Action(NET_FW_ACTION_BLOCK);
    if (FAILED(hr)) return hr;
    hr = rule->put_Direction(spec.direction);
    if (FAILED(hr)) return hr;

    long oldProtocol = NET_FW_IP_PROTOCOL_ANY;
    hr = rule->get_Protocol(&oldProtocol);
    if (FAILED(hr)) return hr;

    // Effacer les restrictions avant de repasser le protocole à ANY. Enabled
    // n'est modifié qu'après succès : une règle désactivée le reste en cas d'échec.
    hr = rule->put_ServiceName(nullptr);
    if (FAILED(hr)) return hr;
    VARIANT noInterfaces;
    VariantInit(&noInterfaces);
    hr = rule->put_Interfaces(noInterfaces);
    VariantClear(&noInterfaces);
    if (FAILED(hr)) return hr;
    hr = rule3->put_LocalAppPackageId(nullptr);
    if (FAILED(hr)) return hr;
    if (oldProtocol == 1 || oldProtocol == 58) {   // ICMP / ICMPv6
        hr = rule->put_IcmpTypesAndCodes(nullptr);
        if (FAILED(hr)) return hr;
    }
    if (oldProtocol == NET_FW_IP_PROTOCOL_TCP || oldProtocol == NET_FW_IP_PROTOCOL_UDP) {
        hr = rule->put_LocalPorts(nullptr);
        if (FAILED(hr)) return hr;
        hr = rule->put_RemotePorts(nullptr);
        if (FAILED(hr)) return hr;
    }
    hr = rule->put_LocalAddresses(CComBSTR(L"*"));
    if (FAILED(hr)) return hr;
    hr = rule->put_RemoteAddresses(CComBSTR(L"*"));
    if (FAILED(hr)) return hr;
    hr = rule->put_InterfaceTypes(CComBSTR(L"All"));
    if (FAILED(hr)) return hr;
    hr = rule3->put_LocalUserAuthorizedList(nullptr);
    if (FAILED(hr)) return hr;
    hr = rule3->put_RemoteUserAuthorizedList(nullptr);
    if (FAILED(hr)) return hr;
    hr = rule3->put_RemoteMachineAuthorizedList(nullptr);
    if (FAILED(hr)) return hr;
    hr = rule3->put_LocalUserOwner(nullptr);
    if (FAILED(hr)) return hr;
    hr = rule3->put_SecureFlags(0);
    if (FAILED(hr)) return hr;

    hr = rule->put_Description(CComBSTR(spec.description));
    if (FAILED(hr)) return hr;
    hr = rule->put_ApplicationName(CComBSTR(exePath.c_str()));
    if (FAILED(hr)) return hr;
    hr = rule->put_Grouping(CComBSTR(kRuleGroup));
    if (FAILED(hr)) return hr;
    hr = rule->put_Profiles(kAllThreeProfiles);
    if (FAILED(hr)) return hr;
    hr = rule->put_Protocol(NET_FW_IP_PROTOCOL_ANY);
    if (FAILED(hr)) return hr;
    return rule->put_Enabled(VARIANT_TRUE);
}

} // namespace

State Check(const std::wstring& exePath) {
    CComPtr<INetFwRules> rules;
    if (FAILED(GetRules(rules)) || !rules) return State::Error;
    for (const RuleSpec& spec : kRules) {
        if (!RuleMatches(rules, spec, exePath)) return State::Missing;
    }
    return State::Present;
}

HRESULT Add(const std::wstring& exePath) {
    CComPtr<INetFwRules> rules;
    HRESULT hr = GetRules(rules);
    if (FAILED(hr) || !rules) return FAILED(hr) ? hr : E_FAIL;

    for (const RuleSpec& spec : kRules) {
        CComBSTR name(spec.name);
        CComPtr<INetFwRule> rule;
        HRESULT itemHr = rules->Item(name, &rule);
        const bool isNew = FAILED(itemHr) || !rule;
        if (isNew) {
            rule.Release();
            hr = CoCreateInstance(CLSID_NetFwRule, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&rule));
            if (FAILED(hr) || !rule) return FAILED(hr) ? hr : E_FAIL;
            hr = rule->put_Name(name);
            if (FAILED(hr)) return hr;
            hr = rule->put_Action(NET_FW_ACTION_BLOCK);
            if (FAILED(hr)) return hr;
            hr = rule->put_Direction(spec.direction);
            if (FAILED(hr)) return hr;
            hr = rule->put_Enabled(VARIANT_FALSE);
            if (FAILED(hr)) return hr;
            // Ajouter d'abord une règle désactivée rend ports et SecureFlags
            // modifiables, sans ouvrir de trafic pendant la configuration.
            hr = rules->Add(rule);
            if (FAILED(hr)) return hr;
        }

        // Une règle existante est modifiée sur place : elle n'est jamais
        // supprimée avant que son remplacement soit prêt.
        hr = ConfigureRule(rule, spec, exePath);
        if (FAILED(hr)) {
            if (isNew) rules->Remove(name);
            return hr;
        }
    }
    return S_OK;
}

} // namespace FirewallRules
