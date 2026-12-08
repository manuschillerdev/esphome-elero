
/**
 * Backend learn-in session state.
 */
type LearnInState = "idle" | "programming" | "wait_up" | "confirming_up" | "wait_down" | "confirming_down" | "complete" | "failed" | "cancelled" | "timed_out" | "pair_p1" | "pair_p2" | "pair_p3" | "pair_wait_direction" | "pair_wait_up" | "pair_wait_down" | "pair_confirming" | "pair_test" | "pair_test_moving" | "pair_need_stop" | "pair_stopping" | "pair_can_save";
export type { LearnInState };