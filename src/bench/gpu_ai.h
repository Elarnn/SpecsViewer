#pragma once

/* "AI image" part of the GPU benchmark (OpenCL).

   A small neural network (a multilayer perceptron, coordinates -> colour)
   with untrained weights made from a seed paints an abstract picture. The
   picture develops from noise in GPU_AI_STEPS steps, like an image
   generator: each step feeds the current picture back into the network and
   moves it towards the network's output. Each step is a real dense network
   pass for every pixel (matrix products, the work AI accelerators are built
   for); a new picture (new seed, new noise) starts when one is finished.

   Fast cards generate a batch of pictures at once (like an image
   generator's batch size), so a batch takes about a second to develop
   instead of flashing by; each picture of a batch has its own network.

   The work of a picture step is fixed, so the score is the number of
   picture steps done. */

#include <stddef.h>

#define GPU_AI_W        512     /* picture, pixels                       */
#define GPU_AI_H        512
#define GPU_AI_STEPS    40      /* steps from noise to the finished image */
#define GPU_AI_HIDDEN   128     /* neurons of a hidden layer              */
#define GPU_AI_INPUTS   32      /* input features of a pixel              */
#define GPU_AI_LAYERS   4       /* hidden x hidden layers                 */
#define GPU_AI_BATCH_MAX 16     /* pictures generated together (1, 4, 16) */
#define GPU_AI_GAP      6       /* pixels between pictures of a grid      */

/* floats of the parameter buffer the ai_params kernel fills */
#define GPU_AI_PARAMS   (96 + GPU_AI_INPUTS * GPU_AI_HIDDEN + GPU_AI_HIDDEN + \
                         GPU_AI_LAYERS * (GPU_AI_HIDDEN * GPU_AI_HIDDEN + GPU_AI_HIDDEN) + \
                         GPU_AI_HIDDEN * 4 + 4)

/* OpenCL C source: kernels ai_params, ai_noise, ai_step, ai_view, ai_cmp.
   Build with -D AI_TP=<pixels per work-group> (64, 32, 16) and -D NU=<neurons
   per work-item> (16, or 8 for Intel GPUs); ai_step then runs in
   work-groups of gpu_ai_group(AI_TP, NU) work-items. A batch: the pictures
   one after another in one buffer. */
const char *gpu_ai_source(size_t *len);
int gpu_ai_group(int tp, int nu);

/* columns of the grid a batch of n pictures is shown in */
int gpu_ai_cols(int n);
/* the batch for a speed of rate picture steps per second: a batch then
   takes one to a few seconds */
int gpu_ai_batch(double rate);

/* floating-point operations of one step (multiply-add = 2) */
double gpu_ai_flops_per_step(void);

/* step s (0 .. GPU_AI_STEPS-1): the share of the way from the current
   picture to the network's output, and the time input of the network */
float gpu_ai_mix(int s);
float gpu_ai_time(int s);
