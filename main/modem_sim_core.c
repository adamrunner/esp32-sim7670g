#include "modem_sim_core.h"

#include <stddef.h>
#include <string.h>

// SIMCom reports CME errors either numerically or verbosely depending on
// AT+CMEE, so match both forms. Numeric codes need a terminator check so
// "+CME ERROR: 10" is not confused with "+CME ERROR: 100".
static bool has_cme_code(const char *resp, const char *code)
{
    static const char prefix[] = "+CME ERROR: ";
    const char *p = resp;
    size_t code_len = strlen(code);

    while ((p = strstr(p, prefix)) != NULL) {
        p += sizeof(prefix) - 1;
        if (strncmp(p, code, code_len) == 0) {
            char next = p[code_len];
            if (next < '0' || next > '9') {
                return true;
            }
        }
    }
    return false;
}

modem_sim_state_t modem_sim_classify(bool command_ok, const char *resp)
{
    if (resp == NULL) {
        resp = "";
    }

    if (command_ok) {
        if (strstr(resp, "+CPIN: READY") != NULL) {
            return MODEM_SIM_READY;
        }
        if (strstr(resp, "+CPIN:") != NULL) {
            return MODEM_SIM_LOCKED;
        }
        return MODEM_SIM_UNKNOWN;
    }

    if (strstr(resp, "SIM not inserted") != NULL || has_cme_code(resp, "10")) {
        return MODEM_SIM_NOT_INSERTED;
    }
    if (strstr(resp, "SIM failure") != NULL || has_cme_code(resp, "13")) {
        return MODEM_SIM_FAILURE;
    }
    if (strstr(resp, "SIM busy") != NULL || has_cme_code(resp, "14")) {
        return MODEM_SIM_BUSY;
    }
    return MODEM_SIM_UNKNOWN;
}

bool modem_sim_state_is_definite(modem_sim_state_t state)
{
    return state != MODEM_SIM_UNKNOWN && state != MODEM_SIM_BUSY;
}

const char *modem_sim_state_name(modem_sim_state_t state)
{
    switch (state) {
    case MODEM_SIM_READY:        return "ready";
    case MODEM_SIM_LOCKED:       return "locked";
    case MODEM_SIM_NOT_INSERTED: return "not_inserted";
    case MODEM_SIM_FAILURE:      return "failure";
    case MODEM_SIM_BUSY:         return "busy";
    case MODEM_SIM_UNKNOWN:
    default:                     return "unknown";
    }
}
