/*
 * Minimal multilayer perceptron for the AI controller, and the .bsnn model
 * file format. Inference is allocation-free after load.
 *
 * File layout (little endian):
 *   char     magic[4] = "BSNN"
 *   uint32   version  = 1
 *   uint32   n_layers            1..BS_MLP_MAX_LAYERS
 *   uint32   dims[n_layers+1]    dims[0] = BS_MLP_IN, dims[n] = 1
 *   uint32   act[n_layers]       0 = linear, 1 = tanh, 2 = relu
 *   float32  in_scale[BS_MLP_IN] feature scaling applied before layer 0
 *   float32  out_scale           applied to the final output
 *   per layer: float32 W[out][in], float32 b[out]
 *   uint32   crc32 of every preceding byte
 *
 * The model id is the crc32, so the guard can tell models apart.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_MLP_H
#define BACKSTOP_MLP_H

#include <stddef.h>
#include <stdint.h>

#define BS_MLP_IN          4
#define BS_MLP_MAX_LAYERS  4
#define BS_MLP_MAX_DIM     1024
#define BS_MLP_MAX_BYTES   (8u * 1024u * 1024u)

enum { BS_ACT_LINEAR = 0, BS_ACT_TANH = 1, BS_ACT_RELU = 2 };

typedef struct {
    uint32_t id;                            /* crc32 of the file */
    uint32_t n_layers;
    uint32_t dims[BS_MLP_MAX_LAYERS + 1];
    uint32_t act[BS_MLP_MAX_LAYERS];
    float    in_scale[BS_MLP_IN];
    float    out_scale;
    float   *W[BS_MLP_MAX_LAYERS];
    float   *b[BS_MLP_MAX_LAYERS];
    float   *scratch[2];
    void    *mem;                           /* single allocation */
    size_t   n_params;
} bs_mlp_t;

uint32_t bs_crc32(const void *data, size_t len);

/* Parse a model from memory. On failure returns a negative code and fills
 * err (if non-NULL) with a short reason. The model owns a copy. */
int  bs_mlp_parse(bs_mlp_t *m, const void *buf, size_t len,
                  char *err, size_t errlen);
int  bs_mlp_load(bs_mlp_t *m, const char *path, char *err, size_t errlen);
void bs_mlp_free(bs_mlp_t *m);

/* features[BS_MLP_IN] -> scalar action */
double bs_mlp_eval(const bs_mlp_t *m, const double features[BS_MLP_IN]);

#endif
