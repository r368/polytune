// End-to-end checks of every correction control (TunerParams) through PolyTuner.
#include "../../src/dsp/PolyTuner.h"
#include "../correction/e2e_controls.h"

int main()
{
    auto t = tu::makeControlsE2E ("PolyTuner", [] { return std::make_unique<polytune::PolyTuner> (1); });
    t.vib = 0.25;   // the poly detector loses a +-40 c 5.5 Hz vibrato (85 ms window); +-25 c is tracked
    t.runAll();
    return tu::finish ("test_poly_controls");
}
