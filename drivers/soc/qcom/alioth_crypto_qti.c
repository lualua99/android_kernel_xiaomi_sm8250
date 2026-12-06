// SPDX-License-Identifier: GPL-2.0-only
/*
 * Alioth: QTI inline-crypto operations that go through the secure world.
 *
 * Ported verbatim (in behaviour) from vendor 4.19:
 *   drivers/soc/qcom/crypto-qti-tz.c  (crypto_qti_tz_raw_secret,
 *					crypto_qti_program_key,
 *					crypto_qti_invalidate_key)
 * Those three calls are pure SCM + qtee_shmbridge, both of which are already
 * ported and verified on this tree (see AGENTS.md pit 68/69).  The ICE mmio
 * enable/debug path from crypto-qti-common.c is intentionally left out: it is
 * only needed for the non-secure ICE register setup and is not on the wrapped
 * key / keyslot path that MIUI's /data uses.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/init.h>
#include <asm/cacheflush.h>

#include <soc/qcom/scm.h>
#include <soc/qcom/qtee_shmbridge.h>
#include <soc/qcom/qseecomi.h>

/* from vendor 4.19 drivers/soc/qcom/crypto-qti-tz.h */
#define TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE	0x5
#define TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE	0x6
#define TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE	0x7

#define TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, \
	TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE)
#define TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, \
	TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE)
#define TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, \
	TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE)

#define TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_2( \
	TZ_SYSCALL_PARAM_TYPE_VAL, TZ_SYSCALL_PARAM_TYPE_VAL)
#define TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_6( \
	TZ_SYSCALL_PARAM_TYPE_VAL, TZ_SYSCALL_PARAM_TYPE_BUF_RW, \
	TZ_SYSCALL_PARAM_TYPE_VAL, TZ_SYSCALL_PARAM_TYPE_VAL, \
	TZ_SYSCALL_PARAM_TYPE_VAL, TZ_SYSCALL_PARAM_TYPE_VAL)
#define TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_4( \
	TZ_SYSCALL_PARAM_TYPE_BUF_RW, TZ_SYSCALL_PARAM_TYPE_VAL, \
	TZ_SYSCALL_PARAM_TYPE_BUF_RW, TZ_SYSCALL_PARAM_TYPE_VAL)

enum {
	ICE_CIPHER_MODE_XTS_128 = 0,
	ICE_CIPHER_MODE_CBC_128 = 1,
	ICE_CIPHER_MODE_XTS_256 = 3,
	ICE_CIPHER_MODE_CBC_256 = 4,
};

#define RAW_SECRET_SIZE		32
#define UFS_CE			10

/* Alioth is UFS.  4.19 defaults to SDCC_CE then overrides from
 * androidboot.bootdevice; our cmdline has no such param, so default to UFS. */
static unsigned int alioth_crypto_storage_type = UFS_CE;

/*
 * Derive the software secret from a hardware-wrapped (ephemerally wrapped)
 * key.  This is the callback used by blk-crypto's HW_WRAPPED key path.
 * 4.19 crypto_qti_tz_raw_secret(), verbatim in behaviour.
 */
int alioth_crypto_derive_sw_secret(const u8 *wrapped_key,
				   unsigned int wrapped_key_size,
				   u8 *secret, unsigned int secret_size)
{
	struct qtee_shm shm_key, shm_secret;
	struct scm_desc desc = {0};
	char *tzbuf_key;
	int err;

	if (wrapped_key_size <= RAW_SECRET_SIZE || secret_size != RAW_SECRET_SIZE)
		return -EINVAL;

	err = qtee_shmbridge_allocate_shm(wrapped_key_size, &shm_key);
	if (err)
		return -ENOMEM;

	err = qtee_shmbridge_allocate_shm(secret_size, &shm_secret);
	if (err) {
		qtee_shmbridge_free_shm(&shm_key);
		return -ENOMEM;
	}

	tzbuf_key = shm_key.vaddr;
	memcpy(tzbuf_key, wrapped_key, wrapped_key_size);
	dcache_clean_inval_poc((unsigned long)tzbuf_key,
			       (unsigned long)tzbuf_key + wrapped_key_size);

	desc.arginfo = TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_PARAM_ID;
	desc.args[0] = shm_key.paddr;
	desc.args[1] = wrapped_key_size;
	desc.args[2] = shm_secret.paddr;
	desc.args[3] = secret_size;

	memset(shm_secret.vaddr, 0, secret_size);
	dcache_clean_inval_poc((unsigned long)shm_secret.vaddr,
			       (unsigned long)shm_secret.vaddr + secret_size);

	err = scm_call2(TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_ID, &desc);
	if (err) {
		pr_err("alioth_crypto: failed to retrieve raw secret (%d)\n", err);
		qtee_shmbridge_free_shm(&shm_key);
		qtee_shmbridge_free_shm(&shm_secret);
		return err;
	}

	dcache_inval_poc((unsigned long)shm_secret.vaddr,
			 (unsigned long)shm_secret.vaddr + secret_size);
	memcpy(secret, shm_secret.vaddr, secret_size);

	qtee_shmbridge_free_shm(&shm_key);
	qtee_shmbridge_free_shm(&shm_secret);
	return 0;
}
EXPORT_SYMBOL_GPL(alioth_crypto_derive_sw_secret);

/*
 * Program an ICE keyslot through TZ.  4.19 crypto_qti_program_key(), but the
 * key comes from a 6.1 struct blk_crypto_key (crypto_cfg nested, no
 * is_hw_wrapped flag).  For a wrapped key we pass the raw wrapped bytes
 * through; TZ unwraps and installs it into the ICE keyslot.
 */
int alioth_crypto_keyslot_program(const u8 *key_raw, unsigned int key_size,
				  unsigned int slot, u8 data_unit_mask)
{
	struct qtee_shm shm;
	struct scm_desc desc = {0};
	char *tzbuf;
	int err;

	err = qtee_shmbridge_allocate_shm(key_size, &shm);
	if (err)
		return -ENOMEM;

	tzbuf = shm.vaddr;
	memcpy(tzbuf, key_raw, key_size);
	dcache_clean_inval_poc((unsigned long)tzbuf,
			       (unsigned long)tzbuf + key_size);

	desc.arginfo = TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_PARAM_ID;
	desc.args[0] = slot;
	desc.args[1] = shm.paddr;
	desc.args[2] = key_size;
	desc.args[3] = ICE_CIPHER_MODE_XTS_256;
	desc.args[4] = data_unit_mask;
	desc.args[5] = alioth_crypto_storage_type;

	err = scm_call2_noretry(TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_ID, &desc);
	qtee_shmbridge_free_shm(&shm);

	if (err)
		pr_err("alioth_crypto: program_key SCM error %d slot %u\n",
		       err, slot);
	return err;
}
EXPORT_SYMBOL_GPL(alioth_crypto_keyslot_program);

/* 4.19 crypto_qti_invalidate_key() */
int alioth_crypto_keyslot_evict(unsigned int slot)
{
	struct scm_desc desc = {0};
	int err;

	desc.arginfo = TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_PARAM_ID;
	desc.args[0] = slot;
	desc.args[1] = alioth_crypto_storage_type;

	err = scm_call2_noretry(TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_ID, &desc);
	if (err)
		pr_err("alioth_crypto: invalidate_key SCM error %d\n", err);
	return err;
}
EXPORT_SYMBOL_GPL(alioth_crypto_keyslot_evict);

/*
 * Fallback entry points used by qcom_scm.c when the DT scm node is absent
 * (__scm == NULL) on this tree.  We must not redefine qcom_scm_ice_*() here:
 * qcom_scm.c is built (CONFIG_QCOM_SCM is selected by DRM_MSM, pinctrl, etc.),
 * so those symbols already exist there.  Instead qcom_scm.c calls into these
 * when __scm is NULL.  Cipher value 3 = AES-256-XTS matches QCOM_SCM_ICE_CIPHER_AES_256_XTS.
 */
bool alioth_crypto_ice_available(void)
{
	return true;
}
EXPORT_SYMBOL_GPL(alioth_crypto_ice_available);

int alioth_crypto_ice_invalidate_key(u32 index)
{
	return alioth_crypto_keyslot_evict(index);
}
EXPORT_SYMBOL_GPL(alioth_crypto_ice_invalidate_key);

int alioth_crypto_ice_set_key(u32 index, const u8 *key, u32 key_size,
			      u32 data_unit_size)
{
	/* data_unit_size here is in 512-byte units, same as our data_unit_mask */
	return alioth_crypto_keyslot_program(key, key_size, index,
					     (u8)data_unit_size);
}
EXPORT_SYMBOL_GPL(alioth_crypto_ice_set_key);

static int __init alioth_crypto_qti_init(void)
{
	/* 4.19 crypto_qti_storage_type(): from androidboot.bootdevice=ufs */
	const char *p = strstr(saved_command_line, "androidboot.bootdevice=");

	if (p && strstr(p, "ufs"))
		alioth_crypto_storage_type = UFS_CE;

	pr_info("alioth_crypto: QTI crypto ready storage_type=%u\n",
		alioth_crypto_storage_type);
	return 0;
}
early_initcall(alioth_crypto_qti_init);

MODULE_LICENSE("GPL");
