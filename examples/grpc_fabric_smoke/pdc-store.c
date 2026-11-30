/*
 * Optional single-rank sink for the gRPC wire smoke. Build against an
 * installed PDC client library; this program does not start a server.
 */
#include "pdc.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIMIT (16u * 1024u * 1024u)

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: pdc-store CONTAINER OBJECT_ID < serialized-object\n");
        return 2;
    }

    int result = 1;
    int initialized_mpi = 0;
    pdcid_t pdc = 0, property = 0, container = 0, object = 0;
    unsigned char *input = malloc(LIMIT + 1);
    unsigned char *check = NULL;
    if (!input)
        goto cleanup;
    size_t n = fread(input, 1, LIMIT + 1, stdin);
    if (ferror(stdin) || n == 0 || n > LIMIT)
        goto cleanup;
    check = malloc(n);
    if (!check)
        goto cleanup;
    /* A no-op or partial read must fail even if the API reports success. */
    for (size_t i = 0; i < n; ++i)
        check[i] = (unsigned char)~input[i];

#ifdef ENABLE_MPI
    if (MPI_Init(&argc, &argv) != MPI_SUCCESS)
        goto cleanup;
    initialized_mpi = 1;
#endif
    pdc = PDCinit("pdc");
    if (!(pdc > 0))
        goto cleanup;
    container = PDCcont_open(argv[1], pdc);
    if (!(container > 0)) {
        property = PDCprop_create(PDC_CONT_CREATE, pdc);
        if (!(property > 0))
            goto cleanup;
        container = PDCcont_create(argv[1], property);
        if (!(container > 0))
            goto cleanup;
    }
    object = PDCobj_put_data(argv[2], input, (uint64_t)n, container);
    if (!(object > 0) || PDCobj_get_data(object, check, (uint64_t)n) < 0 ||
        memcmp(check, input, n))
        goto cleanup;
    result = 0;

cleanup:
    if (object > 0 && PDCobj_close(object) < 0)
        result = 1;
    if (container > 0 && PDCcont_close(container) < 0)
        result = 1;
    if (property > 0 && PDCprop_close(property) < 0)
        result = 1;
    if (pdc > 0 && PDCclose(pdc) < 0)
        result = 1;
#ifdef ENABLE_MPI
    if (initialized_mpi && MPI_Finalize() != MPI_SUCCESS)
        result = 1;
#else
    (void)initialized_mpi;
#endif
    free(check);
    free(input);
    if (result)
        fprintf(stderr, "PDC put/read-back failed\n");
    return result;
}
