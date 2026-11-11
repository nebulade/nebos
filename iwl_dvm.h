/* Intel 6200/6300 (iwlwifi "6000" family) firmware layer ("dvm"): see
 * iwl_dvm.c.  Same entry points as iwl_mvm.h; iwl_fw.c picks one of the two
 * by the probed device family.
 *
 * One BSS RXON context: the AP station is ID 0 (IWL_AP_ID), the broadcast
 * station ID 15 (IWLAGN_BROADCAST_ID); management frames go on the VO
 * queue, non-QoS data on BE. */
#ifndef IWL_DVM_H
#define IWL_DVM_H

int  iwl_dvm_up(unsigned char mac[6]);
int  iwl_dvm_is_up(void);
void iwl_dvm_down(void);
const char *iwl_dvm_state(void);
int  iwl_dvm_poll(void);
int  iwl_dvm_scan_start(void);
int  iwl_dvm_scan_running(void);
int  iwl_dvm_prepare_connect(const unsigned char bssid[6], unsigned int chan,
			     unsigned int beacon_int);
int  iwl_dvm_set_assoc(unsigned short aid, unsigned int beacon_int,
		       unsigned int dtim);
void iwl_dvm_disconnect(void);
int  iwl_dvm_tx_mgmt(const unsigned char *frame, unsigned int len);
int  iwl_dvm_tx_data(const unsigned char *frame, unsigned int len,
		     int protect);
int  iwl_dvm_set_key(int pairwise, int keyidx, const unsigned char key[16],
		     const unsigned char rsc[6]);
void iwl_dvm_clear_keys(void);

#endif
