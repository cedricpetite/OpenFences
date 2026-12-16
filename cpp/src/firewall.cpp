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

    return true;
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
        // Replace any stale rule (old exe path, disabled, wrong action).
        rules->Remove(name);

        CComPtr<INetFwRule> rule;
        hr = CoCreateInstance(CLSID_NetFwRule, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&rule));
        if (FAILED(hr) || !rule) return FAILED(hr) ? hr : E_FAIL;

        hr = rule->put_Name(name);
        if (FAILED(hr)) return hr;
        hr = rule->put_Description(CComBSTR(spec.description));
        if (FAILED(hr)) return hr;
        hr = rule->put_ApplicationName(CComBSTR(exePath.c_str()));
        if (FAILED(hr)) return hr;
        hr = rule->put_Grouping(CComBSTR(kRuleGroup));
        if (FAILED(hr)) return hr;
        hr = rule->put_Action(NET_FW_ACTION_BLOCK);
        if (FAILED(hr)) return hr;
        hr = rule->put_Direction(spec.direction);
        if (FAILED(hr)) return hr;
        hr = rule->put_Enabled(VARIANT_TRUE);
        if (FAILED(hr)) return hr;
        hr = rule->put_Profiles(kAllThreeProfiles);
        if (FAILED(hr)) return hr;
        hr = rule->put_Protocol(NET_FW_IP_PROTOCOL_ANY);
        if (FAILED(hr)) return hr;
        hr = rules->Add(rule);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

} // namespace FirewallRules
