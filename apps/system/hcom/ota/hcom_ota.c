/****************************************************************************
 * \apps\examples\hcom\ota\hcom_ota.c
 *
 *   Meadow Cloud Authentication and Update
 *   Copyright (C) Wilderness Labs. All rights reserved.
 *   Author:  Wilderness Labs
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name NuttX nor the names of its contributors may be
 *    used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#ifdef CONFIG_MEADOW_CLOUD

    #include "../hcom_common.h"
    #include <meadow/hcom_protocol.h>
    #include <meadow/hcom_shared_common.h>

    #include <stdio.h>
    #include <stdlib.h>
    #include <string.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>
    #include <dirent.h>
    #include <sys/stat.h>

/* OS & App updaters */

static void update_info(const char *msg, ...)
{
    char hostMsg[HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH];
    va_list ap;
    va_start(ap, msg);
    vsnprintf(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, msg, ap);
    va_end(ap);
    hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, hostMsg, __FILE__, __LINE__);
}

static int update_file(const char *srcpath, const char *destpath, const char *rollbackpath)
{
    update_info("App Update: %s -> %s\n", srcpath, destpath);
    struct stat statbuf;
    int ret;
    if (stat(destpath, &statbuf) == 0)
    {
        if (rollbackpath)
        {
            ret = update_file(destpath, rollbackpath, NULL);
            if (ret != 0)
            {
                return ret;
            }
        }
        else
        {
            ret = unlink(destpath);
            if (ret != 0)
            {
                return ret;
            }
        }
    }
    ret = rename(srcpath, destpath);
    return ret;
}

// TODO: We have limited stack, convert to iterative
static int deltree(const char *path)
{
    DIR *dir = opendir(path);
    struct dirent *entry;

    if (!dir)
    {
        return 0;
    }

    bool error = false;

    while (((entry = readdir(dir)) != NULL) && !error)
    {
        char full_path[PATH_MAX];
        int full_path_len = snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);
        if ((full_path_len < 0) || ((size_t) full_path_len >= sizeof(full_path)))
        {
            // Path too long to fit full_path; skip rather than act on a truncated path.
            continue;
        }
        //
        //  Skip only the "." and ".." entries, not every name that starts with a dot.
        //
        if ((DIRENT_ISDIRECTORY(entry->d_type)) && (strcmp(entry->d_name, ".") != 0) && (strcmp(entry->d_name, "..") != 0))
        {
            deltree(full_path);
        }
        if (DIRENT_ISFILE(entry->d_type))
        {
            unlink(full_path);
        }
    }
    closedir(dir);

    return rmdir(path);
}

int app_update(void)
{
    DIR *update_dir = opendir(UPDATE_APP_DIR);
    struct dirent *entry;

    if (!update_dir)
    {
        return 0;
    }

    bool error = false;
    int __attribute__((unused)) ret;
    ret = mkdir(ROLLBACK_DIR, 0777);
    update_info("App Update: Applying...");

    // TODO: Recursive copying
    while (((entry = readdir(update_dir)) != NULL) && !error)
    {
        if (DIRENT_ISFILE(entry->d_type))
        {
            char source_path[PATH_MAX];
            char target_path[PATH_MAX];
            char rollback_path[PATH_MAX];
            int source_path_len = snprintf(source_path, sizeof(source_path), "%s%s", UPDATE_APP_DIR, entry->d_name);
            int target_path_len = snprintf(target_path, sizeof(target_path), "/meadow0/%s", entry->d_name);
            int rollback_path_len = snprintf(rollback_path, sizeof(rollback_path), "%s/%s", ROLLBACK_DIR, entry->d_name);
            if ((source_path_len < 0) || ((size_t) source_path_len >= sizeof(source_path)) || (target_path_len < 0) || ((size_t) target_path_len >= sizeof(target_path)) || (rollback_path_len < 0) || ((size_t) rollback_path_len >= sizeof(rollback_path)))
            {
                // File name too long to build a full path; treat as an update failure
                // rather than act on a truncated (and therefore wrong) path.
                error = true;
            }
            else
            {
                if (update_file(source_path, target_path, rollback_path) != 0)
                {
                    error = true;
                }
            }
        }
    }
    closedir(update_dir);
    if (error) // Invalid update; roll back
    {
        deltree(UPDATE_APP_DIR);
        DIR *rollback_dir = opendir(ROLLBACK_DIR);

        if (!rollback_dir)
        {
            return 0;
        }

        // TODO: Recursive copying
        while (((entry = readdir(rollback_dir)) != NULL) && !error)
        {
            if (DIRENT_ISFILE(entry->d_type))
            {
                char source_path[PATH_MAX];
                char target_path[PATH_MAX];
                snprintf(source_path, sizeof(source_path), "%s/%s", ROLLBACK_DIR, entry->d_name);
                snprintf(target_path, sizeof(target_path), "/meadow0/%s", entry->d_name);
                if (update_file(source_path, target_path, NULL) != 0)
                {
                    syslog(LOG_ERR, "Error rolling back update, failed to restore %s to %s\n", source_path, target_path);
                }
            }
        }
        closedir(rollback_dir);
    }
    return 1;
}

    #define OS_BINARY_SIGNATURE_EXT ".sig"

static int validate_signature(const char *path)
{
    // mbedtls_pk_verify ()
    return -1;
}

    #define OS_PART1_BINARY_FILENAME HCOM_NX_FS_NUTTX_UPDATE_FILENAME
    #define OS_PART2_BINARY_FILENAME HCOM_NX_FS_MONO_RUNTIME_FILENAME

int os_update(void)
{
    DIR *update_dir = opendir(UPDATE_OS_DIR);
    struct dirent *entry;

    if (!update_dir)
    {
        return 0;
    }

    bool part1_rollback_happening = false; // TODO: Check OTADATA for rollback

    if (part1_rollback_happening)
    {
        deltree(UPDATE_OS_DIR);
        return -1;
    }

    bool part1_update = false;
    bool part2_update = false;

    while ((entry = readdir(update_dir)) != NULL)
    {
        if (DIRENT_ISFILE(entry->d_type))
        {
            if (!strncmp(entry->d_name, OS_PART1_BINARY_FILENAME, strlen(OS_PART1_BINARY_FILENAME)))
            {
                part1_update = true;
            }
            if (!strncmp(entry->d_name, OS_PART2_BINARY_FILENAME, strlen(OS_PART2_BINARY_FILENAME)))
            {
                part2_update = true;
            }
        }
    }
    closedir(update_dir);

    if (part1_update && part2_update)
    {
        //
        //  validate_signature() is not implemented yet and fails, so an update is not applied.
        //  Applying an image whose signature was not verified would be worse.
        //
        if ((validate_signature(OS_PART1_BINARY_FILENAME) != 0) || (validate_signature(OS_PART2_BINARY_FILENAME) != 0))
        {
            update_info("OS Update: Signature verification failed, update not applied.");
            return -4;
        }
        update_info("OS Update: Applying Part 1...");
        int ret = hcom_via_nx_update_OS1(); // should not return
        update_info("OS Update: Applying Part 1 failed.");
        return (ret != 0) ? ret : -3;       // Distinct from -2, no update files
    }

    if (!part1_update && part2_update)
    {
        if (validate_signature(OS_PART2_BINARY_FILENAME) != 0)
        {
            update_info("OS Update: Signature verification failed, update not applied.");
            return -4;
        }
        update_info("OS Update: Applying Part 2...");
        return hcom_via_nx_update_OS2();
    }

    return -2;
}

int firmware_update(void)
{
    int result = hcom_nx_exec_ex_update_ESP32();
    deltree(UPDATE_FIRMWARE_DIR);
    if (result > 0) // successful update
    {
        update_info("Firmware Update Successful. Restarting...");
        usleep(2 * 1000);
        hcom_via_nx_only_restart_meadow();
    }
    if (result < 0)
    {
        update_info("Firmware Update Failed.");
    }
    return result;
}

/* RSA+AES key generation data + functions */

    #include "mbedtls/error.h"
    #include "mbedtls/pk.h"
    #include "mbedtls/ecdsa.h"
    #include "mbedtls/rsa.h"
    #include "mbedtls/entropy.h"
    #include "mbedtls/ctr_drbg.h"
    #include "mbedtls/platform_util.h"

    #include "meadow/meadow_cloud.h"

static mbedtls_pk_context _key;
static mbedtls_entropy_context _entropy;
static mbedtls_ctr_drbg_context _ctr_drbg;

static const char *_pers = "meadow_cloud_key_generator";
static mbedtls_pk_type_t _key_type = MBEDTLS_PK_RSA;
static const int KEY_SIZE = 4096;
static const int PEM_SIZE = 4096;

    #define DEV_URANDOM_THRESHOLD 32
    #define DEV_RANDOM_THRESHOLD 32

// copied from mbedtls/programs/pkey/gen_key.c
static int dev_random_entropy_poll(void *data, unsigned char *output, size_t len, size_t *olen)
{
    FILE *file;
    size_t ret;
    size_t left = len;
    unsigned char *p = output;
    ((void) data);

    *olen = 0;

    file = fopen("/dev/random", "rb");
    if (file == NULL)
    {
        return (MBEDTLS_ERR_ENTROPY_SOURCE_FAILED);
    }

    while (left > 0)
    {
        /* /dev/random can return much less than requested. If so, try again */
        ret = fread(p, 1, left, file);
        if (ret == 0 && ferror(file))
        {
            fclose(file);
            return (MBEDTLS_ERR_ENTROPY_SOURCE_FAILED);
        }

        p += ret;
        left -= ret;
        sleep(1);
    }
    fclose(file);
    *olen = len;

    return (0);
}

static void ota_rsa_init(void)
{
    int ret;
    mbedtls_mpi N;
    mbedtls_mpi P;
    mbedtls_mpi Q;
    mbedtls_mpi D;
    mbedtls_mpi E;
    mbedtls_mpi DP;
    mbedtls_mpi DQ;
    mbedtls_mpi QP;
    mbedtls_mpi_init(&N);
    mbedtls_mpi_init(&P);
    mbedtls_mpi_init(&Q);
    mbedtls_mpi_init(&D);
    mbedtls_mpi_init(&E);
    mbedtls_mpi_init(&DP);
    mbedtls_mpi_init(&DQ);
    mbedtls_mpi_init(&QP);

    mbedtls_pk_init(&_key);
    mbedtls_ctr_drbg_init(&_ctr_drbg);

    mbedtls_entropy_init(&_entropy);

    ret = mbedtls_entropy_add_source(&_entropy, dev_random_entropy_poll, NULL, DEV_RANDOM_THRESHOLD, MBEDTLS_ENTROPY_SOURCE_STRONG);
    if (ret != 0)
    {
        printf(" failed\n  ! adding /dev/random entropy returned -0x%04x\n", (unsigned int) -ret);
        return;
    }

    ret = mbedtls_entropy_add_source(&_entropy, mbedtls_platform_entropy_poll, NULL, DEV_URANDOM_THRESHOLD, MBEDTLS_ENTROPY_SOURCE_STRONG);
    if (ret != 0)
    {
        printf(" failed\n  ! adding /dev/urandom entropy returned -0x%04x\n", (unsigned int) -ret);
        return;
    }

    ret = mbedtls_ctr_drbg_seed(&_ctr_drbg, mbedtls_entropy_func, &_entropy, (const unsigned char *) _pers, strlen(_pers));
    if (ret != 0)
    {
        printf(" failed\n  ! mbedtls_ctr_drbg_seed returned -0x%04x\n", (unsigned int) -ret);
        return;
    }

    ret = mbedtls_pk_setup(&_key, mbedtls_pk_info_from_type(_key_type));
    if (ret != 0)
    {
        printf(" failed\n  !  mbedtls_pk_setup returned -0x%04x", (unsigned int) -ret);
        return;
    }
}

static void ota_rsa_keygen(unsigned char *private_key_pem, unsigned char *public_key_pem)
{
    //
    //  Marking ret as unused incase the asserts are compiled out as it would generate
    //  a warning about an unused variable otherwise.
    //
    int __attribute__((unused)) ret;
    ota_rsa_init();

    ret = mbedtls_rsa_gen_key(mbedtls_pk_rsa(_key), mbedtls_ctr_drbg_random, &_ctr_drbg, KEY_SIZE, 65537);
    assert(ret == 0);

    ret = mbedtls_pk_write_key_pem(&_key, private_key_pem, PEM_SIZE);
    assert(ret == 0);
    ret = mbedtls_pk_write_pubkey_pem(&_key, public_key_pem, PEM_SIZE);
    assert(ret == 0);
}

void hcom_ota_rqst_register_device(uint32_t userData)
{
    unsigned char private_key_pem[PEM_SIZE];
    unsigned char public_key_pem[PEM_SIZE];
    int private_key_len;
    int public_key_len;

    ota_rsa_keygen(private_key_pem, public_key_pem);
    private_key_len = (int) strlen((char *) private_key_pem); // Less than PEM_SIZE
    public_key_len = (int) strlen((char *) public_key_pem);

    // Send out public key
    hcom_host_send_raw_string_msg(HCOM_HOST_REQUEST_DEVICE_PUBLIC_KEY, 0, (char *) public_key_pem, public_key_len, __FILE__, __LINE__);

    meadow_cloud_provision((const char *) private_key_pem, private_key_len + 1, (const char *) public_key_pem, public_key_len + 1, NULL);

    //
    //  The private key must not be left on the stack for the next function to find.
    //
    mbedtls_platform_zeroize(private_key_pem, sizeof(private_key_pem));
}

int meadow_cloud_decrypt_buf(const unsigned char *encrypted_buf, int encrypted_len, unsigned char *decrypted_buf)
{
    unsigned char *private_key = NULL;
    int len = 0;
    int ret;
    int result = -1;
    unsigned char decrypted[MBEDTLS_MPI_MAX_SIZE];

    //
    //  Local contexts, rather than the file scope ones which hcom_ota_rqst_register_device() uses on
    //  another thread, so concurrent calls do not share (and corrupt) mbedtls state.
    //
    mbedtls_pk_context dec_key;
    mbedtls_entropy_context dec_entropy;
    mbedtls_ctr_drbg_context dec_ctr_drbg;
    size_t olen = 0;

    if (meadow_cloud_retrieve_private_key((const char **) &private_key, &len) != 0)
    {
        //
        //  There is no key, and len has not been set, so nothing can be decrypted.
        //
        printf(" failed\n  ! the private key could not be retrieved\n");
        return -5;
    }

    mbedtls_pk_init(&dec_key);
    mbedtls_ctr_drbg_init(&dec_ctr_drbg);
    mbedtls_entropy_init(&dec_entropy);

    ret = mbedtls_entropy_add_source(&dec_entropy, mbedtls_platform_entropy_poll, NULL, DEV_URANDOM_THRESHOLD, MBEDTLS_ENTROPY_SOURCE_STRONG);
    if (ret != 0)
    {
        printf(" failed\n  ! mbedtls_entropy_add_source returned -0x%04x\n", (unsigned int) -ret);
        result = -3;
        goto cleanup;
    }
    ret = mbedtls_ctr_drbg_seed(&dec_ctr_drbg, mbedtls_entropy_func, &dec_entropy, (const unsigned char *) _pers, strlen(_pers));
    if (ret != 0)
    {
        printf(" failed\n  ! mbedtls_ctr_drbg_seed returned -0x%04x\n", (unsigned int) -ret);
        result = -4;
        goto cleanup;
    }
    ret = mbedtls_pk_parse_key(&dec_key, private_key, len, NULL, 0, mbedtls_ctr_drbg_random, &dec_ctr_drbg);
    if (ret != 0)
    {
        printf(" failed\n  ! mbedtls_pk_parse_key returned -0x%04x\n", -ret);
        result = -1;
        goto cleanup;
    }

    meadow_cloud_release_private_key((char **) &private_key);
    private_key = NULL;

    fflush(stdout);

    ret = mbedtls_pk_decrypt(&dec_key, encrypted_buf, encrypted_len, decrypted, &olen, sizeof(decrypted), mbedtls_ctr_drbg_random, &dec_ctr_drbg);
    if (ret != 0)
    {
        printf(" failed\n  ! mbedtls_pk_decrypt returned -0x%04x\n", -ret);
        result = -2;
        goto cleanup;
    }

    memcpy(decrypted_buf, decrypted, olen);
    result = (int) olen; // At most sizeof(decrypted)

cleanup:
    //
    //  Every exit releases the key, the DRBG and the entropy state.  The private key buffer is
    //  released as well on the paths that failed before it was.
    //
    if (private_key != NULL)
    {
        meadow_cloud_release_private_key((char **) &private_key);
    }
    mbedtls_platform_zeroize(decrypted, sizeof(decrypted));
    mbedtls_pk_free(&dec_key);
    mbedtls_ctr_drbg_free(&dec_ctr_drbg);
    mbedtls_entropy_free(&dec_entropy);
    return result;
}

int meadow_cloud_decrypt_buf_aes(const unsigned char *encrypted_buf, int encrypted_len, const unsigned char *aes_key, unsigned char *iv, unsigned char *decrypted_buf)
{
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    int ret = mbedtls_aes_setkey_dec(&aes, aes_key, 256);
    if (ret == 0)
    {
        ret = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, encrypted_len, iv, encrypted_buf, decrypted_buf);
    }
    mbedtls_aes_free(&aes);
    if (ret != 0)
    {
        printf(" failed\n  ! AES decrypt returned -0x%04x\n", (unsigned int) -ret);
        return -1;
    }
    return encrypted_len;
}

#endif // if defined(CONFIG_MEADOW_CLOUD)