/*
** Copyright (c) 2002-2021, Erik de Castro Lopo <erikd@mega-nerd.com>
** All rights reserved.
**
** This code is released under 2-clause BSD license. Please see the
** file at : https://github.com/libsndfile/libsamplerate/blob/master/COPYING
*/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "common.h"

#define	SINC_MAGIC_MARKER	MAKE_MAGIC (' ', 's', 'i', 'n', 'c', ' ')

/*========================================================================================
*/

#define MAKE_INCREMENT_T(x) 	((increment_t) (x))

#define	SHIFT_BITS				12
#define	FP_ONE					((double) (((increment_t) 1) << SHIFT_BITS))
#define	INV_FP_ONE				(1.0 / FP_ONE)

/* Customixe max channls from Kconfig. */
#ifndef CONFIG_CHAN_NR
#define MAX_CHANNELS			128
#else
#define MAX_CHANNELS 			CONFIG_CHAN_NR
#endif

#if defined(HAVE_SSE2_INTRINSICS) && !defined(USE_TARGET_ATTRIBUTE)
#define USE_SINC_SSE2 1
#endif

/*========================================================================================
*/

typedef int32_t increment_t ;
typedef float	coeff_t ;
typedef int _CHECK_SHIFT_BITS[2 * (SHIFT_BITS < sizeof (increment_t) * 8 - 1) - 1]; /* sanity check. */

#ifdef ENABLE_SINC_FAST_CONVERTER
  #include "fastest_coeffs.h"
#endif
#ifdef ENABLE_SINC_MEDIUM_CONVERTER
  #include "mid_qual_coeffs.h"
#endif
#ifdef ENABLE_SINC_BEST_CONVERTER
  #include "high_qual_coeffs.h"
#endif

typedef struct
{	int		sinc_magic_marker ;

	long	in_count, in_used ;
	long	out_count, out_gen ;

	int		coeff_half_len, index_inc ;

	double	src_ratio, input_index ;

	coeff_t const	*coeffs ;

	int		b_current, b_end, b_real_end, b_len ;

	/* Sure hope noone does more than 128 channels at once. */
	double left_calc [MAX_CHANNELS], right_calc [MAX_CHANNELS] ;

	float	*buffer ;
} SINC_FILTER ;

static SRC_ERROR sinc_multichan_vari_process (SRC_STATE *state, SRC_DATA *data) ;
static SRC_ERROR sinc_oct_vari_process (SRC_STATE *state, SRC_DATA *data) ;
static SRC_ERROR sinc_hex_vari_process (SRC_STATE *state, SRC_DATA *data) ;
static SRC_ERROR sinc_quad_vari_process (SRC_STATE *state, SRC_DATA *data) ;
static SRC_ERROR sinc_stereo_vari_process (SRC_STATE *state, SRC_DATA *data) ;
static SRC_ERROR sinc_mono_vari_process (SRC_STATE *state, SRC_DATA *data) ;

static SRC_ERROR prepare_data (SINC_FILTER *filter, int channels, SRC_DATA *data, int half_filter_chan_len) WARN_UNUSED ;

static void sinc_reset (SRC_STATE *state) ;
static SRC_STATE *sinc_copy (SRC_STATE *state) ;
static void sinc_close (SRC_STATE *state) ;

static SRC_STATE_VT sinc_multichan_state_vt =
{
	sinc_multichan_vari_process,
	sinc_multichan_vari_process,
	sinc_reset,
	sinc_copy,
	sinc_close
} ;

static SRC_STATE_VT sinc_oct_state_vt =
{
	sinc_oct_vari_process,
	sinc_oct_vari_process,
	sinc_reset,
	sinc_copy,
	sinc_close
} ;

static SRC_STATE_VT sinc_hex_state_vt =
{
	sinc_hex_vari_process,
	sinc_hex_vari_process,
	sinc_reset,
	sinc_copy,
	sinc_close
} ;

static SRC_STATE_VT sinc_quad_state_vt =
{
	sinc_quad_vari_process,
	sinc_quad_vari_process,
	sinc_reset,
	sinc_copy,
	sinc_close
} ;

static SRC_STATE_VT sinc_stereo_state_vt =
{
	sinc_stereo_vari_process,
	sinc_stereo_vari_process,
	sinc_reset,
	sinc_copy,
	sinc_close
} ;

static SRC_STATE_VT sinc_mono_state_vt =
{
	sinc_mono_vari_process,
	sinc_mono_vari_process,
	sinc_reset,
	sinc_copy,
	sinc_close
} ;

static inline increment_t
double_to_fp (double x)
{	return (increment_t) (psf_lrint ((x) * FP_ONE)) ;
} /* double_to_fp */

static inline increment_t
int_to_fp (int x)
{	return (((increment_t) (x)) << SHIFT_BITS) ;
} /* int_to_fp */

static inline int
fp_to_int (increment_t x)
{	return (((x) >> SHIFT_BITS)) ;
} /* fp_to_int */

static inline increment_t
fp_fraction_part (increment_t x)
{	return ((x) & ((((increment_t) 1) << SHIFT_BITS) - 1)) ;
} /* fp_fraction_part */

static inline double
fp_to_double (increment_t x)
{	return fp_fraction_part (x) * INV_FP_ONE ;
} /* fp_to_double */

static inline int
int_div_ceil (int divident, int divisor) /* == (int) ceil ((float) divident / divisor) */
{	assert (divident >= 0 && divisor > 0) ; /* For positive numbers only */
	return (divident + (divisor - 1)) / divisor ;
}

/*
** Division-free calculation of (max_filter_index - filter_index) / increment
** using precomputed max_q = max_filter_index / increment and
** max_r = max_filter_index % increment.
** Valid whenever 0 <= filter_index <= increment <= max_filter_index.
*/
static inline int
calc_coeff_count (increment_t max_filter_index, increment_t filter_index, increment_t increment, int max_q, increment_t max_r)
{	assert (increment > 0 && filter_index >= 0 && filter_index <= increment && increment <= max_filter_index) ;
	(void) max_filter_index ;
	(void) increment ;
	return max_q - (filter_index > max_r ? 1 : 0) ;
} /* calc_coeff_count */

static inline double
interp_coeff (const coeff_t *coeffs, int indx, double fraction)
{	return coeffs [indx] + fraction * (coeffs [indx + 1] - coeffs [indx]) ;
} /* interp_coeff */

#ifdef USE_SINC_SSE2
/* Alignment- and strict-aliasing-safe 2-float load/store for SSE2 pairs. */
static inline __m128
sse2_load2_ps (const float *p)
{	double tmp ;
	memcpy (&tmp, p, sizeof (tmp)) ;
	return _mm_castpd_ps (_mm_load_sd (&tmp)) ;
} /* sse2_load2_ps */

static inline void
sse2_store2_ps (float *p, __m128 v)
{	double tmp ;
	_mm_store_sd (&tmp, _mm_castps_pd (v)) ;
	memcpy (p, &tmp, sizeof (tmp)) ;
} /* sse2_store2_ps */

/* Compute [ic_l, ic_r] in a single packed binary64 SSE2 vector (bit-exact with interp_coeff). */
static inline __m128d
sse2_interp_pair (const coeff_t *coeffs, int idx_l, int idx_r, __m128d frac_lr)
{	__m128 cl = sse2_load2_ps (coeffs + idx_l) ;
	__m128 cr = sse2_load2_ps (coeffs + idx_r) ;
	__m128 c0 = _mm_unpacklo_ps (cl, cr) ;	/* [cl0, cr0, cl1, cr1] */
	__m128 c1 = _mm_movehl_ps (c0, c0) ;	/* [cl1, cr1, cl1, cr1] */
	__m128 diff = _mm_sub_ps (c1, c0) ;
	return _mm_add_pd (_mm_cvtps_pd (c0), _mm_mul_pd (frac_lr, _mm_cvtps_pd (diff))) ;
} /* sse2_interp_pair */

static inline __m128d
sse2_mac2 (__m128d acc, __m128d coeff, const float *src)
{	return _mm_add_pd (acc, _mm_mul_pd (coeff, _mm_cvtps_pd (sse2_load2_ps (src)))) ;
} /* sse2_mac2 */

static inline void
sse2_mac4 (__m128d *acc0, __m128d *acc1, __m128d coeff, const float *src)
{	__m128 f = _mm_loadu_ps (src) ;
	*acc0 = _mm_add_pd (*acc0, _mm_mul_pd (coeff, _mm_cvtps_pd (f))) ;
	*acc1 = _mm_add_pd (*acc1, _mm_mul_pd (coeff, _mm_cvtps_pd (_mm_movehl_ps (f, f)))) ;
} /* sse2_mac4 */
#endif

/*----------------------------------------------------------------------------------------
*/

LIBSAMPLERATE_DLL_PRIVATE const char*
sinc_get_name (int src_enum)
{
	switch (src_enum)
	{	case SRC_SINC_BEST_QUALITY :
			return "Best Sinc Interpolator" ;

		case SRC_SINC_MEDIUM_QUALITY :
			return "Medium Sinc Interpolator" ;

		case SRC_SINC_FASTEST :
			return "Fastest Sinc Interpolator" ;

		default: break ;
		} ;

	return NULL ;
} /* sinc_get_descrition */

LIBSAMPLERATE_DLL_PRIVATE const char*
sinc_get_description (int src_enum)
{
	switch (src_enum)
	{	case SRC_SINC_FASTEST :
			return "Band limited sinc interpolation, fastest, 97dB SNR, 80% BW." ;

		case SRC_SINC_MEDIUM_QUALITY :
			return "Band limited sinc interpolation, medium quality, 121dB SNR, 90% BW." ;

		case SRC_SINC_BEST_QUALITY :
			return "Band limited sinc interpolation, best quality, 144dB SNR, 96% BW." ;

		default :
			break ;
		} ;

	return NULL ;
} /* sinc_get_descrition */

static SINC_FILTER *
sinc_filter_new (int converter_type, int channels)
{
	assert (converter_type == SRC_SINC_FASTEST ||
		converter_type == SRC_SINC_MEDIUM_QUALITY ||
		converter_type == SRC_SINC_BEST_QUALITY) ;
	assert (channels > 0 && channels <= MAX_CHANNELS) ;

	SINC_FILTER *priv = (SINC_FILTER *) calloc (1, sizeof (SINC_FILTER)) ;
	if (priv)
	{
		priv->sinc_magic_marker = SINC_MAGIC_MARKER ;
		switch (converter_type)
		{
#ifdef ENABLE_SINC_FAST_CONVERTER
		case SRC_SINC_FASTEST :
			priv->coeffs = fastest_coeffs.coeffs ;
			priv->coeff_half_len = ARRAY_LEN (fastest_coeffs.coeffs) - 2 ;
			priv->index_inc = fastest_coeffs.increment ;
			break ;
#endif
#ifdef ENABLE_SINC_MEDIUM_CONVERTER
		case SRC_SINC_MEDIUM_QUALITY :
			priv->coeffs = slow_mid_qual_coeffs.coeffs ;
			priv->coeff_half_len = ARRAY_LEN (slow_mid_qual_coeffs.coeffs) - 2 ;
			priv->index_inc = slow_mid_qual_coeffs.increment ;
			break ;
#endif
#ifdef ENABLE_SINC_BEST_CONVERTER
		case SRC_SINC_BEST_QUALITY :
			priv->coeffs = slow_high_qual_coeffs.coeffs ;
			priv->coeff_half_len = ARRAY_LEN (slow_high_qual_coeffs.coeffs) - 2 ;
			priv->index_inc = slow_high_qual_coeffs.increment ;
			break ;
#endif
		}

		priv->b_len = 3 * (int) psf_lrint ((priv->coeff_half_len + 2.0) / priv->index_inc * SRC_MAX_RATIO + 1) ;
		priv->b_len = MAX (priv->b_len, 4096) ;
		priv->b_len *= channels ;
		priv->b_len += 1 ; // There is a <= check against samples_in_hand requiring a buffer bigger than the calculation above


		priv->buffer = (float *) calloc (priv->b_len + channels, sizeof (float)) ;
		if (!priv->buffer)
		{
			free (priv) ;
			priv = NULL ;
		}
	}

	return priv ;
}

LIBSAMPLERATE_DLL_PRIVATE SRC_STATE *
sinc_state_new (int converter_type, int channels, SRC_ERROR *error)
{
	assert (converter_type == SRC_SINC_FASTEST ||
		converter_type == SRC_SINC_MEDIUM_QUALITY ||
		converter_type == SRC_SINC_BEST_QUALITY) ;
	assert (channels > 0) ;
	assert (error != NULL) ;

	if (channels > MAX_CHANNELS)
	{
		*error = SRC_ERR_BAD_CHANNEL_COUNT ;
		return NULL ;
	}

	SRC_STATE *state = (SRC_STATE *) calloc (1, sizeof (SRC_STATE)) ;
	if (!state)
	{
		*error = SRC_ERR_MALLOC_FAILED ;
		return NULL ;
	}

	state->channels = channels ;
	state->mode = SRC_MODE_PROCESS ;

	if (state->channels == 1)
		state->vt = &sinc_mono_state_vt ;
	else if (state->channels == 2)
		state->vt = &sinc_stereo_state_vt ;
	else if (state->channels == 4)
		state->vt = &sinc_quad_state_vt ;
	else if (state->channels == 6)
		state->vt = &sinc_hex_state_vt ;
	else if (state->channels == 8)
		state->vt = &sinc_oct_state_vt ;
	else
		state->vt = &sinc_multichan_state_vt ;

	state->private_data = sinc_filter_new (converter_type, state->channels) ;
	if (!state->private_data)
	{
		free (state) ;
		*error = SRC_ERR_MALLOC_FAILED ;
		return NULL ;
	}

	sinc_reset (state) ;

	*error = SRC_ERR_NO_ERROR ;

	return state ;
}

static void
sinc_reset (SRC_STATE *state)
{	SINC_FILTER *filter ;

	filter = (SINC_FILTER*) state->private_data ;
	if (filter == NULL)
		return ;

	filter->b_current = filter->b_end = 0 ;
	filter->b_real_end = -1 ;

	filter->src_ratio = filter->input_index = 0.0 ;

	memset (filter->buffer, 0, filter->b_len * sizeof (filter->buffer [0])) ;

	/* Set this for a sanity check */
	memset (filter->buffer + filter->b_len, 0xAA, state->channels * sizeof (filter->buffer [0])) ;
} /* sinc_reset */

static SRC_STATE *
sinc_copy (SRC_STATE *state)
{
	assert (state != NULL) ;

	if (state->private_data == NULL)
		return NULL ;

	SRC_STATE *to = (SRC_STATE *) calloc (1, sizeof (SRC_STATE)) ;
	if (!to)
		return NULL ;
	memcpy (to, state, sizeof (SRC_STATE)) ;


	SINC_FILTER* from_filter = (SINC_FILTER*) state->private_data ;
	SINC_FILTER *to_filter = (SINC_FILTER *) calloc (1, sizeof (SINC_FILTER)) ;
	if (!to_filter)
	{
		free (to) ;
		return NULL ;
	}
	memcpy (to_filter, from_filter, sizeof (SINC_FILTER)) ;
	to_filter->buffer = (float *) malloc (sizeof (float) * (from_filter->b_len + state->channels)) ;
	if (!to_filter->buffer)
	{
		free (to) ;
		free (to_filter) ;
		return NULL ;
	}
	memcpy (to_filter->buffer, from_filter->buffer, sizeof (float) * (from_filter->b_len + state->channels)) ;

	to->private_data = to_filter ;

	return to ;
} /* sinc_copy */

/*========================================================================================
**	Beware all ye who dare pass this point. There be dragons here.
*/

static inline double
calc_output_single (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int max_q, increment_t max_r)
{	const coeff_t	*coeffs = filter->coeffs ;
	const float		*buffer = filter->buffer ;
	const increment_t max_filter_index = int_to_fp (filter->coeff_half_len) ;
	double			left = 0.0, right = 0.0 ;

	int count_l = calc_coeff_count (max_filter_index, start_filter_index, increment, max_q, max_r) ;
	increment_t fi_l = start_filter_index + count_l * increment ;
	int data_l = filter->b_current - count_l ;
	int n_l = count_l + 1 + (start_filter_index == increment ? 1 : 0) ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	int steps = -data_l ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps ;
		n_l = (steps < n_l) ? (n_l - steps) : 0 ;
		} ;

	increment_t right_start = increment - start_filter_index ;
	int count_r = calc_coeff_count (max_filter_index, right_start, increment, max_q, max_r) ;
	increment_t fi_r = right_start + count_r * increment ;
	int data_r = filter->b_current + 1 + count_r ;
	int n_r = (right_start > 0) ? (count_r + 1) : MAX (count_r, 1) ;

	const float *buf_l = buffer + data_l ;
	const float *buf_r = buffer + data_r ;
	const int n_shared = MIN (n_l, n_r) ;

#ifdef USE_SINC_SSE2
	__m128d acc_lr = _mm_setzero_pd () ;

	if (fp_fraction_part (increment) == 0)
	{	const double frac_l = fp_to_double (fi_l) ;
		const double frac_r = fp_to_double (fi_r) ;
		const __m128d frac_lr = _mm_set_pd (frac_r, frac_l) ;
		const int inc_int = fp_to_int (increment) ;
		int idx_l = fp_to_int (fi_l) ;
		int idx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < n_shared ; k++)
		{	assert (idx_l >= 0 && idx_l + 1 < filter->coeff_half_len + 2) ;
			assert (idx_r >= 0 && idx_r + 1 < filter->coeff_half_len + 2) ;
			__m128d ic_lr = sse2_interp_pair (coeffs, idx_l, idx_r, frac_lr) ;
			__m128 s_lr = _mm_unpacklo_ps (_mm_load_ss (buf_l + k), _mm_load_ss (buf_r - k)) ;
			acc_lr = _mm_add_pd (acc_lr, _mm_mul_pd (ic_lr, _mm_cvtps_pd (s_lr))) ;
			idx_l -= inc_int ;
			idx_r -= inc_int ;
			} ;

		left = _mm_cvtsd_f64 (acc_lr) ;
		right = _mm_cvtsd_f64 (_mm_unpackhi_pd (acc_lr, acc_lr)) ;

		for (int k = n_shared ; k < n_l ; k++)
		{	left += interp_coeff (coeffs, idx_l, frac_l) * buf_l [k] ;
			idx_l -= inc_int ;
			} ;
		for (int k = n_shared ; k < n_r ; k++)
		{	right += interp_coeff (coeffs, idx_r, frac_r) * buf_r [-k] ;
			idx_r -= inc_int ;
			} ;
		}
	else
	{	const __m128d inv_v = _mm_set1_pd (INV_FP_ONE) ;
		const __m128i mask_v = _mm_set1_epi32 ((((increment_t) 1) << SHIFT_BITS) - 1) ;
		const __m128i inc_v = _mm_set1_epi32 (increment) ;
		__m128i fi_v = _mm_set_epi32 (0, 0, fi_r, fi_l) ;

		for (int k = 0 ; k < n_shared ; k++)
		{	int idx_l = fp_to_int (fi_l) ;
			int idx_r = fp_to_int (fi_r) ;
			assert (idx_l >= 0 && idx_l + 1 < filter->coeff_half_len + 2) ;
			assert (idx_r >= 0 && idx_r + 1 < filter->coeff_half_len + 2) ;
			__m128d frac_lr = _mm_mul_pd (_mm_cvtepi32_pd (_mm_and_si128 (fi_v, mask_v)), inv_v) ;
			__m128d ic_lr = sse2_interp_pair (coeffs, idx_l, idx_r, frac_lr) ;
			__m128 s_lr = _mm_unpacklo_ps (_mm_load_ss (buf_l + k), _mm_load_ss (buf_r - k)) ;
			acc_lr = _mm_add_pd (acc_lr, _mm_mul_pd (ic_lr, _mm_cvtps_pd (s_lr))) ;
			fi_v = _mm_sub_epi32 (fi_v, inc_v) ;
			fi_l -= increment ;
			fi_r -= increment ;
			} ;

		left = _mm_cvtsd_f64 (acc_lr) ;
		right = _mm_cvtsd_f64 (_mm_unpackhi_pd (acc_lr, acc_lr)) ;

		for (int k = n_shared ; k < n_l ; k++)
		{	left += interp_coeff (coeffs, fp_to_int (fi_l), fp_to_double (fi_l)) * buf_l [k] ;
			fi_l -= increment ;
			} ;
		for (int k = n_shared ; k < n_r ; k++)
		{	right += interp_coeff (coeffs, fp_to_int (fi_r), fp_to_double (fi_r)) * buf_r [-k] ;
			fi_r -= increment ;
			} ;
		} ;
#else
	if (fp_fraction_part (increment) == 0)
	{	const double frac_l = fp_to_double (fi_l) ;
		const double frac_r = fp_to_double (fi_r) ;
		const int inc_int = fp_to_int (increment) ;
		int idx_l = fp_to_int (fi_l) ;
		int idx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < n_shared ; k++)
		{	left += interp_coeff (coeffs, idx_l, frac_l) * buf_l [k] ;
			right += interp_coeff (coeffs, idx_r, frac_r) * buf_r [-k] ;
			idx_l -= inc_int ;
			idx_r -= inc_int ;
			} ;
		for (int k = n_shared ; k < n_l ; k++)
		{	left += interp_coeff (coeffs, idx_l, frac_l) * buf_l [k] ;
			idx_l -= inc_int ;
			} ;
		for (int k = n_shared ; k < n_r ; k++)
		{	right += interp_coeff (coeffs, idx_r, frac_r) * buf_r [-k] ;
			idx_r -= inc_int ;
			} ;
		}
	else
	{	for (int k = 0 ; k < n_shared ; k++)
		{	left += interp_coeff (coeffs, fp_to_int (fi_l), fp_to_double (fi_l)) * buf_l [k] ;
			right += interp_coeff (coeffs, fp_to_int (fi_r), fp_to_double (fi_r)) * buf_r [-k] ;
			fi_l -= increment ;
			fi_r -= increment ;
			} ;
		for (int k = n_shared ; k < n_l ; k++)
		{	left += interp_coeff (coeffs, fp_to_int (fi_l), fp_to_double (fi_l)) * buf_l [k] ;
			fi_l -= increment ;
			} ;
		for (int k = n_shared ; k < n_r ; k++)
		{	right += interp_coeff (coeffs, fp_to_int (fi_r), fp_to_double (fi_r)) * buf_r [-k] ;
			fi_r -= increment ;
			} ;
		} ;
#endif

	return (left + right) ;
} /* calc_output_single */

#ifdef USE_SINC_SSE2
#define SSE2_ACCUM_CH(ACC, COEFF, PTR, CH) \
	do \
	{	int p = 0 ; \
		for ( ; p + 1 < (CH) / 2 ; p += 2) \
			sse2_mac4 (&(ACC) [p], &(ACC) [p + 1], (COEFF), (PTR) + 2 * p) ; \
		for ( ; p < (CH) / 2 ; p++) \
			(ACC) [p] = sse2_mac2 ((ACC) [p], (COEFF), (PTR) + 2 * p) ; \
	} while (0)

#define DEFINE_FIXED_CALC(NAME, CH) \
static inline void \
NAME (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int max_q, increment_t max_r, double scale, float *output) \
{	const coeff_t	*coeffs = filter->coeffs ; \
	const float		*buffer = filter->buffer ; \
	const increment_t max_filter_index = int_to_fp (filter->coeff_half_len) ; \
 \
	int count_l = calc_coeff_count (max_filter_index, start_filter_index, increment, max_q, max_r) ; \
	increment_t fi_l = start_filter_index + count_l * increment ; \
	int data_l = filter->b_current - (CH) * count_l ; \
	int n_l = count_l + 1 + (start_filter_index == increment ? 1 : 0) ; \
 \
	if (data_l < 0) /* Avoid underflow access to filter->buffer. */ \
	{	int steps = int_div_ceil (-data_l, CH) ; \
		assert (steps <= int_div_ceil (fi_l, increment)) ; \
		fi_l -= increment * steps ; \
		data_l += steps * (CH) ; \
		n_l = (steps < n_l) ? (n_l - steps) : 0 ; \
		} ; \
 \
	increment_t right_start = increment - start_filter_index ; \
	int count_r = calc_coeff_count (max_filter_index, right_start, increment, max_q, max_r) ; \
	increment_t fi_r = right_start + count_r * increment ; \
	int data_r = filter->b_current + (CH) * (1 + count_r) ; \
	int n_r = (right_start > 0) ? (count_r + 1) : MAX (count_r, 1) ; \
 \
	const float *buf_l = buffer + data_l ; \
	const float *buf_r = buffer + data_r ; \
	const int n_shared = MIN (n_l, n_r) ; \
	__m128d left [(CH) / 2], right [(CH) / 2] ; \
	for (int p = 0 ; p < (CH) / 2 ; p++) \
	{	left [p] = _mm_setzero_pd () ; \
		right [p] = _mm_setzero_pd () ; \
		} ; \
 \
	if (fp_fraction_part (increment) == 0) \
	{	const double frac_l = fp_to_double (fi_l) ; \
		const double frac_r = fp_to_double (fi_r) ; \
		const __m128d frac_lr = _mm_set_pd (frac_r, frac_l) ; \
		const int inc_int = fp_to_int (increment) ; \
		int idx_l = fp_to_int (fi_l) ; \
		int idx_r = fp_to_int (fi_r) ; \
 \
		for (int k = 0 ; k < n_shared ; k++) \
		{	assert (idx_l >= 0 && idx_l + 1 < filter->coeff_half_len + 2) ; \
			assert (idx_r >= 0 && idx_r + 1 < filter->coeff_half_len + 2) ; \
			__m128d ic_lr = sse2_interp_pair (coeffs, idx_l, idx_r, frac_lr) ; \
			__m128d ic_l = _mm_unpacklo_pd (ic_lr, ic_lr) ; \
			__m128d ic_r = _mm_unpackhi_pd (ic_lr, ic_lr) ; \
			SSE2_ACCUM_CH (left, ic_l, buf_l, CH) ; \
			SSE2_ACCUM_CH (right, ic_r, buf_r, CH) ; \
			idx_l -= inc_int ; \
			idx_r -= inc_int ; \
			buf_l += (CH) ; \
			buf_r -= (CH) ; \
			} ; \
		for (int k = n_shared ; k < n_l ; k++) \
		{	__m128d ic_l = _mm_set1_pd (interp_coeff (coeffs, idx_l, frac_l)) ; \
			SSE2_ACCUM_CH (left, ic_l, buf_l, CH) ; \
			idx_l -= inc_int ; \
			buf_l += (CH) ; \
			} ; \
		for (int k = n_shared ; k < n_r ; k++) \
		{	__m128d ic_r = _mm_set1_pd (interp_coeff (coeffs, idx_r, frac_r)) ; \
			SSE2_ACCUM_CH (right, ic_r, buf_r, CH) ; \
			idx_r -= inc_int ; \
			buf_r -= (CH) ; \
			} ; \
		} \
	else \
	{	const __m128d inv_v = _mm_set1_pd (INV_FP_ONE) ; \
		const __m128i mask_v = _mm_set1_epi32 ((((increment_t) 1) << SHIFT_BITS) - 1) ; \
		const __m128i inc_v = _mm_set1_epi32 (increment) ; \
		__m128i fi_v = _mm_set_epi32 (0, 0, fi_r, fi_l) ; \
 \
		for (int k = 0 ; k < n_shared ; k++) \
		{	int idx_l = fp_to_int (fi_l) ; \
			int idx_r = fp_to_int (fi_r) ; \
			assert (idx_l >= 0 && idx_l + 1 < filter->coeff_half_len + 2) ; \
			assert (idx_r >= 0 && idx_r + 1 < filter->coeff_half_len + 2) ; \
			__m128d frac_lr = _mm_mul_pd (_mm_cvtepi32_pd (_mm_and_si128 (fi_v, mask_v)), inv_v) ; \
			__m128d ic_lr = sse2_interp_pair (coeffs, idx_l, idx_r, frac_lr) ; \
			__m128d ic_l = _mm_unpacklo_pd (ic_lr, ic_lr) ; \
			__m128d ic_r = _mm_unpackhi_pd (ic_lr, ic_lr) ; \
			SSE2_ACCUM_CH (left, ic_l, buf_l, CH) ; \
			SSE2_ACCUM_CH (right, ic_r, buf_r, CH) ; \
			fi_v = _mm_sub_epi32 (fi_v, inc_v) ; \
			fi_l -= increment ; \
			fi_r -= increment ; \
			buf_l += (CH) ; \
			buf_r -= (CH) ; \
			} ; \
		for (int k = n_shared ; k < n_l ; k++) \
		{	__m128d ic_l = _mm_set1_pd (interp_coeff (coeffs, fp_to_int (fi_l), fp_to_double (fi_l))) ; \
			SSE2_ACCUM_CH (left, ic_l, buf_l, CH) ; \
			fi_l -= increment ; \
			buf_l += (CH) ; \
			} ; \
		for (int k = n_shared ; k < n_r ; k++) \
		{	__m128d ic_r = _mm_set1_pd (interp_coeff (coeffs, fp_to_int (fi_r), fp_to_double (fi_r))) ; \
			SSE2_ACCUM_CH (right, ic_r, buf_r, CH) ; \
			fi_r -= increment ; \
			buf_r -= (CH) ; \
			} ; \
		} ; \
 \
	__m128d sc = _mm_set1_pd (scale) ; \
	for (int p = 0 ; p < (CH) / 2 ; p++) \
	{	__m128d sum = _mm_mul_pd (sc, _mm_add_pd (left [p], right [p])) ; \
		sse2_store2_ps (output + 2 * p, _mm_cvtpd_ps (sum)) ; \
		} ; \
}
#else
#define DEFINE_FIXED_CALC(NAME, CH) \
static inline void \
NAME (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int max_q, increment_t max_r, double scale, float *output) \
{	const coeff_t	*coeffs = filter->coeffs ; \
	const float		*buffer = filter->buffer ; \
	const increment_t max_filter_index = int_to_fp (filter->coeff_half_len) ; \
	double			left [CH] = { 0.0 }, right [CH] = { 0.0 } ; \
 \
	int count_l = calc_coeff_count (max_filter_index, start_filter_index, increment, max_q, max_r) ; \
	increment_t fi_l = start_filter_index + count_l * increment ; \
	int data_l = filter->b_current - (CH) * count_l ; \
	int n_l = count_l + 1 + (start_filter_index == increment ? 1 : 0) ; \
 \
	if (data_l < 0) /* Avoid underflow access to filter->buffer. */ \
	{	int steps = int_div_ceil (-data_l, CH) ; \
		assert (steps <= int_div_ceil (fi_l, increment)) ; \
		fi_l -= increment * steps ; \
		data_l += steps * (CH) ; \
		n_l = (steps < n_l) ? (n_l - steps) : 0 ; \
		} ; \
 \
	increment_t right_start = increment - start_filter_index ; \
	int count_r = calc_coeff_count (max_filter_index, right_start, increment, max_q, max_r) ; \
	increment_t fi_r = right_start + count_r * increment ; \
	int data_r = filter->b_current + (CH) * (1 + count_r) ; \
	int n_r = (right_start > 0) ? (count_r + 1) : MAX (count_r, 1) ; \
 \
	const float *buf_l = buffer + data_l ; \
	const float *buf_r = buffer + data_r ; \
 \
	if (fp_fraction_part (increment) == 0) \
	{	const double frac_l = fp_to_double (fi_l) ; \
		const double frac_r = fp_to_double (fi_r) ; \
		const int inc_int = fp_to_int (increment) ; \
		int idx_l = fp_to_int (fi_l) ; \
		int idx_r = fp_to_int (fi_r) ; \
 \
		for (int k = 0 ; k < n_l ; k++) \
		{	double ic = interp_coeff (coeffs, idx_l, frac_l) ; \
			for (int ch = 0 ; ch < (CH) ; ch++) \
				left [ch] += ic * buf_l [ch] ; \
			idx_l -= inc_int ; \
			buf_l += (CH) ; \
			} ; \
		for (int k = 0 ; k < n_r ; k++) \
		{	double ic = interp_coeff (coeffs, idx_r, frac_r) ; \
			for (int ch = 0 ; ch < (CH) ; ch++) \
				right [ch] += ic * buf_r [ch] ; \
			idx_r -= inc_int ; \
			buf_r -= (CH) ; \
			} ; \
		} \
	else \
	{	for (int k = 0 ; k < n_l ; k++) \
		{	double ic = interp_coeff (coeffs, fp_to_int (fi_l), fp_to_double (fi_l)) ; \
			for (int ch = 0 ; ch < (CH) ; ch++) \
				left [ch] += ic * buf_l [ch] ; \
			fi_l -= increment ; \
			buf_l += (CH) ; \
			} ; \
		for (int k = 0 ; k < n_r ; k++) \
		{	double ic = interp_coeff (coeffs, fp_to_int (fi_r), fp_to_double (fi_r)) ; \
			for (int ch = 0 ; ch < (CH) ; ch++) \
				right [ch] += ic * buf_r [ch] ; \
			fi_r -= increment ; \
			buf_r -= (CH) ; \
			} ; \
		} ; \
 \
	for (int ch = 0 ; ch < (CH) ; ch++) \
		output [ch] = (float) (scale * (left [ch] + right [ch])) ; \
}
#endif

DEFINE_FIXED_CALC (calc_output_stereo, 2)
DEFINE_FIXED_CALC (calc_output_quad, 4)
DEFINE_FIXED_CALC (calc_output_hex, 6)
DEFINE_FIXED_CALC (calc_output_oct, 8)

static inline void
calc_output_multi (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int max_q, increment_t max_r, int channels, double scale, float *output)
{	const coeff_t	*coeffs = filter->coeffs ;
	const float		*buffer = filter->buffer ;
	double			*left = filter->left_calc ;
	double			*right = filter->right_calc ;
	const increment_t max_filter_index = int_to_fp (filter->coeff_half_len) ;

	int count_l = calc_coeff_count (max_filter_index, start_filter_index, increment, max_q, max_r) ;
	increment_t fi_l = start_filter_index + count_l * increment ;
	int data_l = filter->b_current - channels * count_l ;
	int n_l = count_l + 1 + (start_filter_index == increment ? 1 : 0) ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	int steps = int_div_ceil (-data_l, channels) ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps * channels ;
		n_l = (steps < n_l) ? (n_l - steps) : 0 ;
		} ;

	increment_t right_start = increment - start_filter_index ;
	int count_r = calc_coeff_count (max_filter_index, right_start, increment, max_q, max_r) ;
	increment_t fi_r = right_start + count_r * increment ;
	int data_r = filter->b_current + channels * (1 + count_r) ;
	int n_r = (right_start > 0) ? (count_r + 1) : MAX (count_r, 1) ;

	const float *buf_l = buffer + data_l ;
	const float *buf_r = buffer + data_r ;

	for (int ch = 0 ; ch < channels ; ch++)
	{	left [ch] = 0.0 ;
		right [ch] = 0.0 ;
		} ;

	if (fp_fraction_part (increment) == 0)
	{	const double frac_l = fp_to_double (fi_l) ;
		const double frac_r = fp_to_double (fi_r) ;
		const int inc_int = fp_to_int (increment) ;
		int idx_l = fp_to_int (fi_l) ;
		int idx_r = fp_to_int (fi_r) ;
		int k = 0 ;

		for ( ; k + 3 < n_l ; k += 4)
		{	double ic0 = interp_coeff (coeffs, idx_l, frac_l) ;
			double ic1 = interp_coeff (coeffs, idx_l - inc_int, frac_l) ;
			double ic2 = interp_coeff (coeffs, idx_l - 2 * inc_int, frac_l) ;
			double ic3 = interp_coeff (coeffs, idx_l - 3 * inc_int, frac_l) ;
			const float *b0 = buf_l ;
			const float *b1 = buf_l + channels ;
			const float *b2 = buf_l + 2 * channels ;
			const float *b3 = buf_l + 3 * channels ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] = (((left [ch] + ic0 * b0 [ch]) + ic1 * b1 [ch]) + ic2 * b2 [ch]) + ic3 * b3 [ch] ;
			idx_l -= 4 * inc_int ;
			buf_l += 4 * channels ;
			} ;
		for ( ; k < n_l ; k++)
		{	double ic = interp_coeff (coeffs, idx_l, frac_l) ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] += ic * buf_l [ch] ;
			idx_l -= inc_int ;
			buf_l += channels ;
			} ;

		k = 0 ;
		for ( ; k + 3 < n_r ; k += 4)
		{	double ic0 = interp_coeff (coeffs, idx_r, frac_r) ;
			double ic1 = interp_coeff (coeffs, idx_r - inc_int, frac_r) ;
			double ic2 = interp_coeff (coeffs, idx_r - 2 * inc_int, frac_r) ;
			double ic3 = interp_coeff (coeffs, idx_r - 3 * inc_int, frac_r) ;
			const float *b0 = buf_r ;
			const float *b1 = buf_r - channels ;
			const float *b2 = buf_r - 2 * channels ;
			const float *b3 = buf_r - 3 * channels ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] = (((right [ch] + ic0 * b0 [ch]) + ic1 * b1 [ch]) + ic2 * b2 [ch]) + ic3 * b3 [ch] ;
			idx_r -= 4 * inc_int ;
			buf_r -= 4 * channels ;
			} ;
		for ( ; k < n_r ; k++)
		{	double ic = interp_coeff (coeffs, idx_r, frac_r) ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] += ic * buf_r [ch] ;
			idx_r -= inc_int ;
			buf_r -= channels ;
			} ;
		}
	else
	{	int k = 0 ;
		for ( ; k + 3 < n_l ; k += 4)
		{	increment_t f1 = fi_l - increment ;
			increment_t f2 = f1 - increment ;
			increment_t f3 = f2 - increment ;
			double ic0 = interp_coeff (coeffs, fp_to_int (fi_l), fp_to_double (fi_l)) ;
			double ic1 = interp_coeff (coeffs, fp_to_int (f1), fp_to_double (f1)) ;
			double ic2 = interp_coeff (coeffs, fp_to_int (f2), fp_to_double (f2)) ;
			double ic3 = interp_coeff (coeffs, fp_to_int (f3), fp_to_double (f3)) ;
			const float *b0 = buf_l ;
			const float *b1 = buf_l + channels ;
			const float *b2 = buf_l + 2 * channels ;
			const float *b3 = buf_l + 3 * channels ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] = (((left [ch] + ic0 * b0 [ch]) + ic1 * b1 [ch]) + ic2 * b2 [ch]) + ic3 * b3 [ch] ;
			fi_l = f3 - increment ;
			buf_l += 4 * channels ;
			} ;
		for ( ; k < n_l ; k++)
		{	double ic = interp_coeff (coeffs, fp_to_int (fi_l), fp_to_double (fi_l)) ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] += ic * buf_l [ch] ;
			fi_l -= increment ;
			buf_l += channels ;
			} ;

		k = 0 ;
		for ( ; k + 3 < n_r ; k += 4)
		{	increment_t f1 = fi_r - increment ;
			increment_t f2 = f1 - increment ;
			increment_t f3 = f2 - increment ;
			double ic0 = interp_coeff (coeffs, fp_to_int (fi_r), fp_to_double (fi_r)) ;
			double ic1 = interp_coeff (coeffs, fp_to_int (f1), fp_to_double (f1)) ;
			double ic2 = interp_coeff (coeffs, fp_to_int (f2), fp_to_double (f2)) ;
			double ic3 = interp_coeff (coeffs, fp_to_int (f3), fp_to_double (f3)) ;
			const float *b0 = buf_r ;
			const float *b1 = buf_r - channels ;
			const float *b2 = buf_r - 2 * channels ;
			const float *b3 = buf_r - 3 * channels ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] = (((right [ch] + ic0 * b0 [ch]) + ic1 * b1 [ch]) + ic2 * b2 [ch]) + ic3 * b3 [ch] ;
			fi_r = f3 - increment ;
			buf_r -= 4 * channels ;
			} ;
		for ( ; k < n_r ; k++)
		{	double ic = interp_coeff (coeffs, fp_to_int (fi_r), fp_to_double (fi_r)) ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] += ic * buf_r [ch] ;
			fi_r -= increment ;
			buf_r -= channels ;
			} ;
		} ;

	for (int ch = 0 ; ch < channels ; ch++)
		output [ch] = (float) (scale * (left [ch] + right [ch])) ;

	return ;
} /* calc_output_multi */

#define DEFINE_SINC_PROCESS(FN_NAME, CH_EXPR, TERM_CMP, CALL_EXPR) \
static SRC_ERROR \
FN_NAME (SRC_STATE *state, SRC_DATA *data) \
{	SINC_FILTER *filter ; \
	double		input_index, src_ratio, count, float_increment, scale, inv_ratio, terminate, rem ; \
	increment_t	increment, start_filter_index, max_filter_index, max_coeff_r ; \
	int			half_filter_chan_len, samples_in_hand, max_coeff_q, const_ratio ; \
 \
	if (state->private_data == NULL) \
		return SRC_ERR_NO_PRIVATE ; \
 \
	filter = (SINC_FILTER*) state->private_data ; \
 \
	/* If there is not a problem, this will be optimised out. */ \
	if (sizeof (filter->buffer [0]) != sizeof (data->data_in [0])) \
		return SRC_ERR_SIZE_INCOMPATIBILITY ; \
 \
	const int channels = (CH_EXPR) ; \
 \
	filter->in_count = data->input_frames * channels ; \
	filter->out_count = data->output_frames * channels ; \
	filter->in_used = filter->out_gen = 0 ; \
 \
	src_ratio = state->last_ratio ; \
 \
	if (is_bad_src_ratio (src_ratio)) \
		return SRC_ERR_BAD_INTERNAL_STATE ; \
 \
	/* Check the sample rate ratio wrt the buffer len. */ \
	count = (filter->coeff_half_len + 2.0) / filter->index_inc ; \
	if (MIN (state->last_ratio, data->src_ratio) < 1.0) \
		count /= MIN (state->last_ratio, data->src_ratio) ; \
 \
	/* Maximum coefficients on either side of center point. */ \
	half_filter_chan_len = channels * (int) (psf_lrint (count) + 1) ; \
 \
	input_index = state->last_position ; \
 \
	rem = fmod_one (input_index) ; \
	filter->b_current = (filter->b_current + channels * psf_lrint (input_index - rem)) % filter->b_len ; \
	input_index = rem ; \
 \
	terminate = 1.0 / src_ratio + 1e-20 ; \
 \
	const_ratio = (filter->out_count <= 0 || fabs (state->last_ratio - data->src_ratio) <= 1e-10) ; \
	max_filter_index = int_to_fp (filter->coeff_half_len) ; \
	float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ; \
	increment = double_to_fp (float_increment) ; \
	scale = float_increment / filter->index_inc ; \
	inv_ratio = 1.0 / src_ratio ; \
	max_coeff_q = max_filter_index / increment ; \
	max_coeff_r = max_filter_index - max_coeff_q * increment ; \
 \
	/* Main processing loop. */ \
	while (filter->out_gen < filter->out_count) \
	{ \
		/* Need to reload buffer? */ \
		samples_in_hand = filter->b_end - filter->b_current ; \
		if (samples_in_hand < 0) \
			samples_in_hand += filter->b_len ; \
 \
		if (samples_in_hand <= half_filter_chan_len) \
		{	if ((state->error = prepare_data (filter, channels, data, half_filter_chan_len)) != 0) \
				return state->error ; \
 \
			samples_in_hand = filter->b_end - filter->b_current ; \
			if (samples_in_hand < 0) \
				samples_in_hand += filter->b_len ; \
			if (samples_in_hand <= half_filter_chan_len) \
				break ; \
			} ; \
 \
		/* This is the termination condition. */ \
		if (filter->b_real_end >= 0) \
		{	if (filter->b_current + input_index + terminate TERM_CMP filter->b_real_end) \
				break ; \
			} ; \
 \
		if (!const_ratio) \
		{	src_ratio = state->last_ratio + filter->out_gen * (data->src_ratio - state->last_ratio) / filter->out_count ; \
			float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ; \
			increment = double_to_fp (float_increment) ; \
			scale = float_increment / filter->index_inc ; \
			inv_ratio = 1.0 / src_ratio ; \
			max_coeff_q = max_filter_index / increment ; \
			max_coeff_r = max_filter_index - max_coeff_q * increment ; \
			} ; \
 \
		start_filter_index = double_to_fp (input_index * float_increment) ; \
 \
		CALL_EXPR ; \
		filter->out_gen += channels ; \
 \
		/* Figure out the next index. */ \
		input_index += inv_ratio ; \
		rem = fmod_one (input_index) ; \
 \
		int next_b = filter->b_current + channels * psf_lrint (input_index - rem) ; \
		filter->b_current = (next_b < filter->b_len) ? next_b : (next_b % filter->b_len) ; \
		input_index = rem ; \
		} ; \
 \
	state->last_position = input_index ; \
 \
	/* Save current ratio rather than target ratio. */ \
	state->last_ratio = src_ratio ; \
 \
	data->input_frames_used = filter->in_used / channels ; \
	data->output_frames_gen = filter->out_gen / channels ; \
 \
	return SRC_ERR_NO_ERROR ; \
}

DEFINE_SINC_PROCESS (sinc_mono_vari_process, 1, >,
	data->data_out [filter->out_gen] = (float) (scale * calc_output_single (filter, increment, start_filter_index, max_coeff_q, max_coeff_r)))

DEFINE_SINC_PROCESS (sinc_stereo_vari_process, 2, >=,
	calc_output_stereo (filter, increment, start_filter_index, max_coeff_q, max_coeff_r, scale, data->data_out + filter->out_gen))

DEFINE_SINC_PROCESS (sinc_quad_vari_process, 4, >=,
	calc_output_quad (filter, increment, start_filter_index, max_coeff_q, max_coeff_r, scale, data->data_out + filter->out_gen))

DEFINE_SINC_PROCESS (sinc_hex_vari_process, 6, >=,
	calc_output_hex (filter, increment, start_filter_index, max_coeff_q, max_coeff_r, scale, data->data_out + filter->out_gen))

DEFINE_SINC_PROCESS (sinc_oct_vari_process, 8, >=,
	calc_output_oct (filter, increment, start_filter_index, max_coeff_q, max_coeff_r, scale, data->data_out + filter->out_gen))

DEFINE_SINC_PROCESS (sinc_multichan_vari_process, state->channels, >=,
	calc_output_multi (filter, increment, start_filter_index, max_coeff_q, max_coeff_r, channels, scale, data->data_out + filter->out_gen))

/*----------------------------------------------------------------------------------------
*/

static SRC_ERROR
prepare_data (SINC_FILTER *filter, int channels, SRC_DATA *data, int half_filter_chan_len)
{	int len = 0 ;

	if (filter->b_real_end >= 0)
		return SRC_ERR_NO_ERROR ;	/* Should be terminating. Just return. */

	if (data->data_in == NULL)
		return SRC_ERR_NO_ERROR ;

	if (filter->b_current == 0)
	{	/* Initial state. Set up zeros at the start of the buffer and
		** then load new data after that.
		*/
		len = filter->b_len - 2 * half_filter_chan_len ;

		filter->b_current = filter->b_end = half_filter_chan_len ;
		}
	else if (filter->b_end + half_filter_chan_len + channels < filter->b_len)
	{	/*  Load data at current end position. */
		len = MAX (filter->b_len - filter->b_current - half_filter_chan_len, 0) ;
		}
	else
	{	/* Move data at end of buffer back to the start of the buffer. */
		len = filter->b_end - filter->b_current ;
		memmove (filter->buffer, filter->buffer + filter->b_current - half_filter_chan_len,
						(half_filter_chan_len + len) * sizeof (filter->buffer [0])) ;

		filter->b_current = half_filter_chan_len ;
		filter->b_end = filter->b_current + len ;

		/* Now load data at current end of buffer. */
		len = MAX (filter->b_len - filter->b_current - half_filter_chan_len, 0) ;
		} ;

	len = MIN ((int) (filter->in_count - filter->in_used), len) ;
	len -= (len % channels) ;

	if (len < 0 || filter->b_end + len > filter->b_len)
		return SRC_ERR_SINC_PREPARE_DATA_BAD_LEN ;

	memcpy (filter->buffer + filter->b_end, data->data_in + filter->in_used,
						len * sizeof (filter->buffer [0])) ;

	filter->b_end += len ;
	filter->in_used += len ;

	if (filter->in_used == filter->in_count &&
			filter->b_end - filter->b_current < 2 * half_filter_chan_len && data->end_of_input)
	{	/* Handle the case where all data in the current buffer has been
		** consumed and this is the last buffer.
		*/

		if (filter->b_len - filter->b_end < half_filter_chan_len + 5)
		{	/* If necessary, move data down to the start of the buffer. */
			len = filter->b_end - filter->b_current ;
			memmove (filter->buffer, filter->buffer + filter->b_current - half_filter_chan_len,
							(half_filter_chan_len + len) * sizeof (filter->buffer [0])) ;

			filter->b_current = half_filter_chan_len ;
			filter->b_end = filter->b_current + len ;
			} ;

		filter->b_real_end = filter->b_end ;
		len = half_filter_chan_len + 5 ;

		if (len < 0 || filter->b_end + len > filter->b_len)
			len = filter->b_len - filter->b_end ;

		memset (filter->buffer + filter->b_end, 0, len * sizeof (filter->buffer [0])) ;
		filter->b_end += len ;
		} ;

	return SRC_ERR_NO_ERROR ;
} /* prepare_data */

static void
sinc_close (SRC_STATE *state)
{
	if (state)
	{
		SINC_FILTER *sinc = (SINC_FILTER *) state->private_data ;
		if (sinc)
		{
			if (sinc->buffer)
			{
				free (sinc->buffer) ;
				sinc->buffer = NULL ;
			}
			free (sinc) ;
			sinc = NULL ;
		}
		free (state) ;
		state = NULL ;
	}
} /* sinc_close */
