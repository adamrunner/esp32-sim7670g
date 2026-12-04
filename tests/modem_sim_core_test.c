#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "modem_sim_core.h"

static void test_ready_and_locked(void)
{
    assert(modem_sim_classify(true, "\r\n+CPIN: READY\r\n\r\nOK\r\n")
           == MODEM_SIM_READY);
    assert(modem_sim_classify(true, "+CPIN: SIM PIN\r\nOK")
           == MODEM_SIM_LOCKED);
    assert(modem_sim_classify(true, "+CPIN: SIM PUK\r\nOK")
           == MODEM_SIM_LOCKED);
    assert(modem_sim_classify(true, "OK") == MODEM_SIM_UNKNOWN);
}

static void test_cme_errors_verbose_and_numeric(void)
{
    assert(modem_sim_classify(false, "+CME ERROR: SIM not inserted")
           == MODEM_SIM_NOT_INSERTED);
    assert(modem_sim_classify(false, "\r\n+CME ERROR: 10\r\n")
           == MODEM_SIM_NOT_INSERTED);
    assert(modem_sim_classify(false, "+CME ERROR: SIM failure")
           == MODEM_SIM_FAILURE);
    assert(modem_sim_classify(false, "+CME ERROR: 13") == MODEM_SIM_FAILURE);
    assert(modem_sim_classify(false, "+CME ERROR: SIM busy")
           == MODEM_SIM_BUSY);
    assert(modem_sim_classify(false, "+CME ERROR: 14") == MODEM_SIM_BUSY);
}

static void test_numeric_codes_need_a_terminator(void)
{
    assert(modem_sim_classify(false, "+CME ERROR: 100") == MODEM_SIM_UNKNOWN);
    assert(modem_sim_classify(false, "+CME ERROR: 130") == MODEM_SIM_UNKNOWN);
}

static void test_no_usable_answer_is_unknown(void)
{
    assert(modem_sim_classify(false, NULL) == MODEM_SIM_UNKNOWN);
    assert(modem_sim_classify(false, "") == MODEM_SIM_UNKNOWN);
    assert(modem_sim_classify(false, "ERROR") == MODEM_SIM_UNKNOWN);
    assert(modem_sim_classify(true, NULL) == MODEM_SIM_UNKNOWN);
}

static void test_definite_states_and_names(void)
{
    assert(modem_sim_state_is_definite(MODEM_SIM_READY));
    assert(modem_sim_state_is_definite(MODEM_SIM_LOCKED));
    assert(modem_sim_state_is_definite(MODEM_SIM_NOT_INSERTED));
    assert(modem_sim_state_is_definite(MODEM_SIM_FAILURE));
    assert(!modem_sim_state_is_definite(MODEM_SIM_BUSY));
    assert(!modem_sim_state_is_definite(MODEM_SIM_UNKNOWN));
    assert(strcmp(modem_sim_state_name(MODEM_SIM_NOT_INSERTED),
                  "not_inserted") == 0);
    assert(strcmp(modem_sim_state_name((modem_sim_state_t)99),
                  "unknown") == 0);
}

int main(void)
{
    test_ready_and_locked();
    test_cme_errors_verbose_and_numeric();
    test_numeric_codes_need_a_terminator();
    test_no_usable_answer_is_unknown();
    test_definite_states_and_names();
    puts("Modem SIM core tests: ok");
    return 0;
}
