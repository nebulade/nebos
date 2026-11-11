/* Firmware-layer dispatch for wifi.c: the 7000 family (7265D/3165) runs
 * iwl_mvm.c, the 6000 family (6200/6300) iwl_dvm.c.  The family comes from
 * the PCI probe (iwl_is_dvm()); every call has the iwl_mvm.h semantics. */
#ifndef IWL_FW_H
#define IWL_FW_H

int  iwlfw_up(unsigned char mac[6]);
void iwlfw_down(void);
const char *iwlfw_state(void);
int  iwlfw_poll(void);
int  iwlfw_scan_start(void);
int  iwlfw_scan_running(void);
int  iwlfw_prepare_connect(const unsigned char bssid[6], unsigned int chan,
			   unsigned int beacon_int);
int  iwlfw_set_assoc(unsigned short aid, unsigned int beacon_int,
		     unsigned int dtim);
void iwlfw_disconnect(void);
int  iwlfw_tx_mgmt(const unsigned char *frame, unsigned int len);
int  iwlfw_tx_data(const unsigned char *frame, unsigned int len, int protect);
int  iwlfw_set_key(int pairwise, int keyidx, const unsigned char key[16],
		   const unsigned char rsc[6]);
void iwlfw_clear_keys(void);

#endif
