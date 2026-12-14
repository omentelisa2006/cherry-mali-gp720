/* Diagnostic build only (NX_DIAG). A 1 Hz read-only memory sampler that writes "[diag]" lines into the run log. */
#ifndef NX_DIAG_SAMPLER_H
#define NX_DIAG_SAMPLER_H
int diag_start(int log_fd);   /* 0 started; a failure is logged and the game runs on */
void diag_stop(void);         /* stops and joins the sampler; no-op when it was not started */
#endif
