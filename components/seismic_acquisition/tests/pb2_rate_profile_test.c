#include <assert.h>
#include "seismic_rate_profile.h"

int main(void)
{
    const uint32_t rates[] = {500, 2000, 4000, 5000, 10000, 15000,
                              20000, 40000, 80000, 100000, 125000, 200000};
    assert(seismic_rate_profile_count() == sizeof rates / sizeof *rates);
    for (size_t i = 0; i < seismic_rate_profile_count(); ++i) {
        const seismic_rate_profile_t *p = seismic_rate_profile_at(i);
        assert(p->sample_rate_hz == rates[i]);
        assert(seismic_rate_profile_find(rates[i]) == p);
        assert(!p->max_record_seconds && !seismic_rate_profile_record_limit_ms(rates[i]));
    }
    assert(!seismic_rate_profile_find(200001) && !seismic_rate_profile_find(16000));
    return 0;
}
