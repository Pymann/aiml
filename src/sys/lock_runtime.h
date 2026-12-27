#pragma once
// lock (spec/26 §3): `slot` is the variable itself, one pointer to the mutex.
extern "C" {
void aiml_lock_init(void** slot);
void aiml_lock_acquire(void** slot);
void aiml_lock_release(void** slot);
}
