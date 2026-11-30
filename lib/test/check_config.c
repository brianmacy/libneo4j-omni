/* vi:set ts=4 sw=4 expandtab:
 *
 * Copyright 2016, Chris Leishman (http://github.com/cleishm)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "../../config.h"
#include "../src/client_config.h"
#include <check.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>


#if defined(__ELF__)
// strdup failure injection for neo4j_config_dup. On ELF this definition in the test executable interposes on libc's
// strdup for every caller, the library included. Disarmed (0) it behaves like strdup. Armed with N, the Nth call
// from then on returns NULL with ENOMEM and disarms. Mach-O's two-level namespace does not interpose, so the test
// that needs it is ELF-only.
static int strdup_fail_countdown = 0;

char *strdup(const char *s)
{
    if (strdup_fail_countdown > 0 && --strdup_fail_countdown == 0)
    {
        errno = ENOMEM;
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d != NULL)
    {
        memcpy(d, s, n);
    }
    return d;
}
#endif


START_TEST (test_neo4j_config_create_and_release)
{
    neo4j_config_t *config = neo4j_new_config();
    ck_assert(config != NULL);
    neo4j_config_free(config);
}
END_TEST

START_TEST (test_neo4j_config_set_supported_versions)
{
  neo4j_config_t *config = neo4j_new_config();
  ck_assert(config->supported_versions != NULL);
  ck_assert_str_eq
    (neo4j_config_get_supported_versions(config), "5.0 4.4 3.0 1.0 "); // default
  ck_assert_int_eq
    (neo4j_config_set_supported_versions(config, "5.4"),0);
  ck_assert_int_eq
    (neo4j_config_set_supported_versions(config, "5.6-5.1,4.3-4,3,2"),0);
  ck_assert_str_eq
    (neo4j_config_get_supported_versions(config), "5.6-5.1 4.3-4.0 3.0 2.0 ");
  ck_assert_int_eq
    (config->supported_versions[0].major, 5);
  ck_assert_int_eq
    (config->supported_versions[0].minor, 6);
  ck_assert_int_eq
    (config->supported_versions[0].and_lower, 5);
  ck_assert_int_eq
    (config->supported_versions[1].major, 4);
  ck_assert_int_eq
    (config->supported_versions[1].minor, 3);
  ck_assert_int_eq
    (config->supported_versions[1].and_lower, 3);
  ck_assert_int_eq
    (config->supported_versions[2].major, 3);
  ck_assert_int_eq
    (config->supported_versions[2].minor, 0);
  ck_assert_int_eq
    (config->supported_versions[2].and_lower, 0);
  ck_assert_int_eq
    (config->supported_versions[3].major, 2);
  ck_assert_int_eq
    (config->supported_versions[3].minor, 0);
  ck_assert_int_eq
    (config->supported_versions[3].and_lower, 0);

		   
  ck_assert_int_eq
    (neo4j_config_set_supported_versions(config, "5.6,6.3-6.1,4"),0);
  ck_assert_str_eq
    (neo4j_config_get_supported_versions(config), "5.6 6.3-6.1 4.0 ");
  ck_assert_int_eq
    (neo4j_config_set_supported_versions(config, "5.4,4.3-4,3,crap"),-1);
  ck_assert_str_eq
    (neo4j_config_get_supported_versions(config), "5.0 4.4 3.0 1.0 "); // default
  

  

}
END_TEST

#if defined(__ELF__)
// A strdup failure part-way through neo4j_config_dup must free only the copies it made. Before ae868cf the copy
// aliased the source's strings (memcpy), so the failure path freed the source's password and known_hosts_file;
// freeing the source afterwards was a double free (ASan / glibc abort).
START_TEST (test_neo4j_config_dup_failure_leaves_source_intact)
{
    neo4j_config_t *config = neo4j_new_config();
    ck_assert(config != NULL);
    ck_assert_int_eq(neo4j_config_set_username(config, "user"), 0);
    ck_assert_int_eq(neo4j_config_set_password(config, "secret"), 0);
    ck_assert_int_eq(neo4j_config_set_known_hosts_file(config, "/nonexistent/known_hosts"), 0);

    strdup_fail_countdown = 2; // username copies, password fails
    neo4j_config_t *dup = neo4j_config_dup(config);
    int errsv = errno;
    strdup_fail_countdown = 0;
    ck_assert(dup == NULL);
    ck_assert_int_eq(errsv, ENOMEM);

    ck_assert_str_eq(config->username, "user");
    ck_assert_str_eq(config->password, "secret");
    ck_assert_str_eq(config->known_hosts_file, "/nonexistent/known_hosts");

    // The source still owns its strings, and a successful copy owns separate ones.
    dup = neo4j_config_dup(config);
    ck_assert(dup != NULL);
    ck_assert_ptr_ne(dup->username, config->username);
    ck_assert_ptr_ne(dup->password, config->password);
    ck_assert_ptr_ne(dup->known_hosts_file, config->known_hosts_file);
    neo4j_config_free(dup);
    neo4j_config_free(config);
}
END_TEST
#endif

TCase* config_tcase(void)
{
    TCase *tc = tcase_create("config");
    tcase_add_test(tc, test_neo4j_config_create_and_release);
    tcase_add_test(tc, test_neo4j_config_set_supported_versions);
#if defined(__ELF__)
    tcase_add_test(tc, test_neo4j_config_dup_failure_leaves_source_intact);
#endif
    return tc;
}
