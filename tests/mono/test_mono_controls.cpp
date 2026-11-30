// End-to-end checks of every correction control (TunerParams) through MonoTuner.
#include "../../src/dsp/MonoTuner.h"
#include "../correction/e2e_controls.h"

int main()
{
    auto t = tu::makeControlsE2E ("MonoTuner", [] { return std::make_unique<polytune::MonoTuner>(); });
    t.runAll();
    return tu::finish ("test_mono_controls");
}
