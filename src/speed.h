#pragma once

// Windows slows down processes that are not in front (power throttling, coarse timers, GPU
// scheduling): EP1ReTraced inside the game never is, and it renders the race all the same.
void keepFullSpeed();
