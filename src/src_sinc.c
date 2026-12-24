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

#if defined (_MSC_VER)
#define SINC_RESTRICT __restrict
#elif defined (__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#define SINC_RESTRICT restrict
#else
#define SINC_RESTRICT
#endif

#if defined (HAVE_SSE2_INTRINSICS) && !defined (USE_TARGET_ATTRIBUTE)
#define SINC_USE_SSE2 1
#else
#define SINC_USE_SSE2 0
#endif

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

static inline int
sinc_samples_in_hand (int b_end, int b_current, int b_len)
{	int diff = b_end - b_current ;
	if (diff < 0)
		diff += b_len ;
	else if (diff >= b_len)
		diff -= b_len ;
	return diff ;
} /* sinc_samples_in_hand */

static inline int
sinc_advance_current (int b_current, int step, int b_len)
{	b_current += step ;
	if (b_current >= b_len)
	{	b_current -= b_len ;
		if (b_current >= b_len)
			b_current %= b_len ;
		} ;
	return b_current ;
} /* sinc_advance_current */

static inline double
sinc_lerp_coeff (const coeff_t *coeffs, increment_t filter_index)
{	double fraction = fp_to_double (filter_index) ;
	int indx = fp_to_int (filter_index) ;
	return coeffs [indx] + fraction * (coeffs [indx + 1] - coeffs [indx]) ;
} /* sinc_lerp_coeff */

static inline double
sinc_lerp_coeff_const_frac (const coeff_t *coeffs, int indx, double fraction)
{	return coeffs [indx] + fraction * (coeffs [indx + 1] - coeffs [indx]) ;
} /* sinc_lerp_coeff_const_frac */

#if SINC_USE_SSE2
static inline __m128d
sinc_load_f32x2_as_f64x2 (const float *p)
{	return _mm_cvtps_pd (_mm_castsi128_ps (_mm_loadl_epi64 ((const __m128i *) p))) ;
} /* sinc_load_f32x2_as_f64x2 */

static inline void
sinc_load_f32x4_as_f64x2 (const float *p, __m128d *lo, __m128d *hi)
{	__m128 v = _mm_loadu_ps (p) ;
	*lo = _mm_cvtps_pd (v) ;
	*hi = _mm_cvtps_pd (_mm_movehl_ps (v, v)) ;
} /* sinc_load_f32x4_as_f64x2 */
#endif

static double
calc_output_single (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int base_count, increment_t base_rem)
{	const coeff_t * SINC_RESTRICT coeffs = filter->coeffs ;
	const float * SINC_RESTRICT buf = filter->buffer ;
	double		left, right ;
	increment_t	fi_l, fi_r, r0 ;
	int			data_l, data_r, coeff_count_l, coeff_count_r, steps, n_l, n_r, common ;

	/* Left half setup. */
	coeff_count_l = (start_filter_index <= base_rem) ? base_count : (base_count - 1) ;
	fi_l = start_filter_index + coeff_count_l * increment ;
	data_l = filter->b_current - coeff_count_l ;
	steps = 0 ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	steps = -data_l ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps ;
	}
	n_l = (fi_l >= MAKE_INCREMENT_T (0)) ? (coeff_count_l - steps + 1 + (start_filter_index >= increment ? 1 : 0)) : 0 ;

	/* Right half setup. */
	r0 = increment - start_filter_index ;
	coeff_count_r = (r0 <= base_rem) ? base_count : (base_count - 1) ;
	fi_r = r0 + coeff_count_r * increment ;
	data_r = filter->b_current + 1 + coeff_count_r ;
	n_r = (r0 > MAKE_INCREMENT_T (0)) ? (coeff_count_r + 1) : MAX (coeff_count_r, 1) ;

	left = 0.0 ;
	right = 0.0 ;
	common = MIN (n_l, n_r) ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < common ; k++)
		{	assert (indx_l >= 0 && indx_l + 1 < filter->coeff_half_len + 2) ;
			assert (indx_r >= 0 && indx_r + 1 < filter->coeff_half_len + 2) ;
			assert (data_l >= 0 && data_l < filter->b_end) ;
			assert (data_r >= 0 && data_r < filter->b_end) ;
			left += sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) * buf [data_l] ;
			right += sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) * buf [data_r] ;
			indx_l -= int_inc ;
			indx_r -= int_inc ;
			data_l ++ ;
			data_r -- ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	assert (indx_l >= 0 && indx_l + 1 < filter->coeff_half_len + 2) ;
			assert (data_l >= 0 && data_l < filter->b_end) ;
			left += sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) * buf [data_l] ;
			indx_l -= int_inc ;
			data_l ++ ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	assert (indx_r >= 0 && indx_r + 1 < filter->coeff_half_len + 2) ;
			assert (data_r >= 0 && data_r < filter->b_end) ;
			right += sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) * buf [data_r] ;
			indx_r -= int_inc ;
			data_r -- ;
			} ;
		}
	else
	{	for (int k = 0 ; k < common ; k++)
		{	assert (fp_to_int (fi_l) >= 0 && fp_to_int (fi_l) + 1 < filter->coeff_half_len + 2) ;
			assert (fp_to_int (fi_r) >= 0 && fp_to_int (fi_r) + 1 < filter->coeff_half_len + 2) ;
			assert (data_l >= 0 && data_l < filter->b_end) ;
			assert (data_r >= 0 && data_r < filter->b_end) ;
			left += sinc_lerp_coeff (coeffs, fi_l) * buf [data_l] ;
			right += sinc_lerp_coeff (coeffs, fi_r) * buf [data_r] ;
			fi_l -= increment ;
			fi_r -= increment ;
			data_l ++ ;
			data_r -- ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	assert (fp_to_int (fi_l) >= 0 && fp_to_int (fi_l) + 1 < filter->coeff_half_len + 2) ;
			assert (data_l >= 0 && data_l < filter->b_end) ;
			left += sinc_lerp_coeff (coeffs, fi_l) * buf [data_l] ;
			fi_l -= increment ;
			data_l ++ ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	assert (fp_to_int (fi_r) >= 0 && fp_to_int (fi_r) + 1 < filter->coeff_half_len + 2) ;
			assert (data_r >= 0 && data_r < filter->b_end) ;
			right += sinc_lerp_coeff (coeffs, fi_r) * buf [data_r] ;
			fi_r -= increment ;
			data_r -- ;
			} ;
		} ;

	return (left + right) ;
} /* calc_output_single */

static void
calc_output_single_x2 (const coeff_t * SINC_RESTRICT coeffs, const float * SINC_RESTRICT buf,
	increment_t increment, int base_count, increment_t base_rem,
	increment_t sfi0, int b_cur0, increment_t sfi1, int b_cur1, double scale, float * SINC_RESTRICT output)
{	int ccl0 = (sfi0 <= base_rem) ? base_count : (base_count - 1) ;
	int ccl1 = (sfi1 <= base_rem) ? base_count : (base_count - 1) ;
	increment_t fi_l0 = sfi0 + ccl0 * increment ;
	increment_t fi_l1 = sfi1 + ccl1 * increment ;
	const float *bl0 = buf + (b_cur0 - ccl0) ;
	const float *bl1 = buf + (b_cur1 - ccl1) ;
	int nl0 = ccl0 + 1 + (sfi0 >= increment ? 1 : 0) ;
	int nl1 = ccl1 + 1 + (sfi1 >= increment ? 1 : 0) ;

	increment_t r0_0 = increment - sfi0 ;
	increment_t r0_1 = increment - sfi1 ;
	int ccr0 = (r0_0 <= base_rem) ? base_count : (base_count - 1) ;
	int ccr1 = (r0_1 <= base_rem) ? base_count : (base_count - 1) ;
	increment_t fi_r0 = r0_0 + ccr0 * increment ;
	increment_t fi_r1 = r0_1 + ccr1 * increment ;
	const float *br0 = buf + (b_cur0 + 1 + ccr0) ;
	const float *br1 = buf + (b_cur1 + 1 + ccr1) ;
	int nr0 = (r0_0 > MAKE_INCREMENT_T (0)) ? (ccr0 + 1) : MAX (ccr0, 1) ;
	int nr1 = (r0_1 > MAKE_INCREMENT_T (0)) ? (ccr1 + 1) : MAX (ccr1, 1) ;

	int common = MIN (MIN (nl0, nr0), MIN (nl1, nr1)) ;
	double left0 = 0.0, right0 = 0.0, left1 = 0.0, right1 = 0.0 ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double fl0 = fp_to_double (fi_l0), fl1 = fp_to_double (fi_l1) ;
		double fr0 = fp_to_double (fi_r0), fr1 = fp_to_double (fi_r1) ;
		int il0 = fp_to_int (fi_l0), il1 = fp_to_int (fi_l1) ;
		int ir0 = fp_to_int (fi_r0), ir1 = fp_to_int (fi_r1) ;

#if SINC_USE_SSE2
		__m128d lv = _mm_setzero_pd () ;
		__m128d rv = _mm_setzero_pd () ;
		__m128d flv = _mm_set_pd (fl1, fl0) ;
		__m128d frv = _mm_set_pd (fr1, fr0) ;

		for (int k = 0 ; k < common ; k++)
		{	float cl0 = coeffs [il0], dl_c0 = coeffs [il0 + 1] - cl0 ;
			float cl1 = coeffs [il1], dl_c1 = coeffs [il1 + 1] - cl1 ;
			__m128d icl = _mm_add_pd (_mm_set_pd (cl1, cl0), _mm_mul_pd (flv, _mm_set_pd (dl_c1, dl_c0))) ;
			lv = _mm_add_pd (lv, _mm_mul_pd (icl, _mm_set_pd (bl1 [k], bl0 [k]))) ;

			float cr0 = coeffs [ir0], dr_c0 = coeffs [ir0 + 1] - cr0 ;
			float cr1 = coeffs [ir1], dr_c1 = coeffs [ir1 + 1] - cr1 ;
			__m128d icr = _mm_add_pd (_mm_set_pd (cr1, cr0), _mm_mul_pd (frv, _mm_set_pd (dr_c1, dr_c0))) ;
			rv = _mm_add_pd (rv, _mm_mul_pd (icr, _mm_set_pd (br1 [-k], br0 [-k]))) ;

			il0 -= int_inc ; il1 -= int_inc ;
			ir0 -= int_inc ; ir1 -= int_inc ;
			} ;

		left0 = _mm_cvtsd_f64 (lv) ;
		left1 = _mm_cvtsd_f64 (_mm_unpackhi_pd (lv, lv)) ;
		right0 = _mm_cvtsd_f64 (rv) ;
		right1 = _mm_cvtsd_f64 (_mm_unpackhi_pd (rv, rv)) ;
#else
		for (int k = 0 ; k < common ; k++)
		{	left0 += sinc_lerp_coeff_const_frac (coeffs, il0, fl0) * bl0 [k] ;
			right0 += sinc_lerp_coeff_const_frac (coeffs, ir0, fr0) * br0 [-k] ;
			left1 += sinc_lerp_coeff_const_frac (coeffs, il1, fl1) * bl1 [k] ;
			right1 += sinc_lerp_coeff_const_frac (coeffs, ir1, fr1) * br1 [-k] ;
			il0 -= int_inc ; il1 -= int_inc ;
			ir0 -= int_inc ; ir1 -= int_inc ;
			} ;
#endif

		for (int k = common ; k < nl0 ; k++)
		{	left0 += sinc_lerp_coeff_const_frac (coeffs, il0, fl0) * bl0 [k] ;
			il0 -= int_inc ;
			} ;
		for (int k = common ; k < nr0 ; k++)
		{	right0 += sinc_lerp_coeff_const_frac (coeffs, ir0, fr0) * br0 [-k] ;
			ir0 -= int_inc ;
			} ;
		for (int k = common ; k < nl1 ; k++)
		{	left1 += sinc_lerp_coeff_const_frac (coeffs, il1, fl1) * bl1 [k] ;
			il1 -= int_inc ;
			} ;
		for (int k = common ; k < nr1 ; k++)
		{	right1 += sinc_lerp_coeff_const_frac (coeffs, ir1, fr1) * br1 [-k] ;
			ir1 -= int_inc ;
			} ;
		}
	else
	{
#if SINC_USE_SSE2
		__m128d lv = _mm_setzero_pd () ;
		__m128d rv = _mm_setzero_pd () ;
		__m128d inv_fp = _mm_set1_pd (INV_FP_ONE) ;
		__m128i v_inc = _mm_set1_epi32 (increment) ;
		__m128i v_mask = _mm_set1_epi32 ((1 << SHIFT_BITS) - 1) ;
		__m128i v_fi = _mm_set_epi32 (fi_r1, fi_r0, fi_l1, fi_l0) ;

		for (int k = 0 ; k < common ; k++)
		{	__m128i v_frac = _mm_and_si128 (v_fi, v_mask) ;
			__m128i v_idx = _mm_srai_epi32 (v_fi, SHIFT_BITS) ;
			v_fi = _mm_sub_epi32 (v_fi, v_inc) ;

			int il0 = _mm_cvtsi128_si32 (v_idx) ;
			int il1 = _mm_cvtsi128_si32 (_mm_srli_si128 (v_idx, 4)) ;
			__m128d flv = _mm_mul_pd (_mm_cvtepi32_pd (v_frac), inv_fp) ;
			float cl0 = coeffs [il0], dl_c0 = coeffs [il0 + 1] - cl0 ;
			float cl1 = coeffs [il1], dl_c1 = coeffs [il1 + 1] - cl1 ;
			__m128d icl = _mm_add_pd (_mm_set_pd (cl1, cl0), _mm_mul_pd (flv, _mm_set_pd (dl_c1, dl_c0))) ;
			lv = _mm_add_pd (lv, _mm_mul_pd (icl, _mm_set_pd (bl1 [k], bl0 [k]))) ;

			int ir0 = _mm_cvtsi128_si32 (_mm_srli_si128 (v_idx, 8)) ;
			int ir1 = _mm_cvtsi128_si32 (_mm_srli_si128 (v_idx, 12)) ;
			__m128d frv = _mm_mul_pd (_mm_cvtepi32_pd (_mm_srli_si128 (v_frac, 8)), inv_fp) ;
			float cr0 = coeffs [ir0], dr_c0 = coeffs [ir0 + 1] - cr0 ;
			float cr1 = coeffs [ir1], dr_c1 = coeffs [ir1 + 1] - cr1 ;
			__m128d icr = _mm_add_pd (_mm_set_pd (cr1, cr0), _mm_mul_pd (frv, _mm_set_pd (dr_c1, dr_c0))) ;
			rv = _mm_add_pd (rv, _mm_mul_pd (icr, _mm_set_pd (br1 [-k], br0 [-k]))) ;
			} ;

		left0 = _mm_cvtsd_f64 (lv) ;
		left1 = _mm_cvtsd_f64 (_mm_unpackhi_pd (lv, lv)) ;
		right0 = _mm_cvtsd_f64 (rv) ;
		right1 = _mm_cvtsd_f64 (_mm_unpackhi_pd (rv, rv)) ;

		fi_l0 -= common * increment ;
		fi_l1 -= common * increment ;
		fi_r0 -= common * increment ;
		fi_r1 -= common * increment ;
#else
		for (int k = 0 ; k < common ; k++)
		{	left0 += sinc_lerp_coeff (coeffs, fi_l0) * bl0 [k] ;
			right0 += sinc_lerp_coeff (coeffs, fi_r0) * br0 [-k] ;
			left1 += sinc_lerp_coeff (coeffs, fi_l1) * bl1 [k] ;
			right1 += sinc_lerp_coeff (coeffs, fi_r1) * br1 [-k] ;
			fi_l0 -= increment ; fi_l1 -= increment ;
			fi_r0 -= increment ; fi_r1 -= increment ;
			} ;
#endif

		for (int k = common ; k < nl0 ; k++)
		{	left0 += sinc_lerp_coeff (coeffs, fi_l0) * bl0 [k] ;
			fi_l0 -= increment ;
			} ;
		for (int k = common ; k < nr0 ; k++)
		{	right0 += sinc_lerp_coeff (coeffs, fi_r0) * br0 [-k] ;
			fi_r0 -= increment ;
			} ;
		for (int k = common ; k < nl1 ; k++)
		{	left1 += sinc_lerp_coeff (coeffs, fi_l1) * bl1 [k] ;
			fi_l1 -= increment ;
			} ;
		for (int k = common ; k < nr1 ; k++)
		{	right1 += sinc_lerp_coeff (coeffs, fi_r1) * br1 [-k] ;
			fi_r1 -= increment ;
			} ;
		} ;

	output [0] = (float) (scale * (left0 + right0)) ;
	output [1] = (float) (scale * (left1 + right1)) ;
} /* calc_output_single_x2 */

static SRC_ERROR
sinc_mono_vari_process (SRC_STATE *state, SRC_DATA *data)
{	SINC_FILTER *filter ;
	double		input_index, src_ratio, count, float_increment, terminate, rem, scale, inv_src_ratio ;
	increment_t	increment, start_filter_index, max_filter_index, base_rem, last_increment ;
	int			half_filter_chan_len, samples_in_hand, base_count, constant_ratio ;

	if (state->private_data == NULL)
		return SRC_ERR_NO_PRIVATE ;

	filter = (SINC_FILTER*) state->private_data ;

	/* If there is not a problem, this will be optimised out. */
	if (sizeof (filter->buffer [0]) != sizeof (data->data_in [0]))
		return SRC_ERR_SIZE_INCOMPATIBILITY ;

	filter->in_count = data->input_frames * state->channels ;
	filter->out_count = data->output_frames * state->channels ;
	filter->in_used = filter->out_gen = 0 ;

	src_ratio = state->last_ratio ;

	if (is_bad_src_ratio (src_ratio))
		return SRC_ERR_BAD_INTERNAL_STATE ;

	/* Check the sample rate ratio wrt the buffer len. */
	count = (filter->coeff_half_len + 2.0) / filter->index_inc ;
	if (MIN (state->last_ratio, data->src_ratio) < 1.0)
		count /= MIN (state->last_ratio, data->src_ratio) ;

	/* Maximum coefficientson either side of center point. */
	half_filter_chan_len = state->channels * (int) (psf_lrint (count) + 1) ;

	input_index = state->last_position ;

	rem = fmod_one (input_index) ;
	filter->b_current = sinc_advance_current (filter->b_current, state->channels * psf_lrint (input_index - rem), filter->b_len) ;
	input_index = rem ;

	terminate = 1.0 / src_ratio + 1e-20 ;

	max_filter_index = int_to_fp (filter->coeff_half_len) ;
	constant_ratio = (fabs (state->last_ratio - data->src_ratio) <= 1e-10) ;
	inv_src_ratio = 1.0 / src_ratio ;
	float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
	increment = double_to_fp (float_increment) ;
	scale = float_increment / filter->index_inc ;
	base_count = max_filter_index / increment ;
	base_rem = max_filter_index - base_count * increment ;
	last_increment = increment ;

	/* Main processing loop. */
	while (filter->out_gen < filter->out_count)
	{
		/* Need to reload buffer? */
		samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;

		if (samples_in_hand <= half_filter_chan_len)
		{	if ((state->error = prepare_data (filter, state->channels, data, half_filter_chan_len)) != 0)
				return state->error ;

			samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;
			if (samples_in_hand <= half_filter_chan_len)
				break ;
			} ;

		/* This is the termination condition. */
		if (filter->b_real_end >= 0)
		{	if (filter->b_current + input_index + terminate > filter->b_real_end)
				break ;
			}
		else if (constant_ratio && filter->out_gen + 1 < filter->out_count)
		{	int b_cur0 = filter->b_current ;
			double idx1 = input_index + inv_src_ratio ;
			double rem1 = fmod_one (idx1) ;
			int b_cur1 = sinc_advance_current (b_cur0, psf_lrint (idx1 - rem1), filter->b_len) ;
			idx1 = rem1 ;

			if (b_cur0 >= base_count && b_cur1 >= base_count &&
				sinc_samples_in_hand (filter->b_end, b_cur1, filter->b_len) > half_filter_chan_len)
			{	increment_t sfi0 = double_to_fp (input_index * float_increment) ;
				increment_t sfi1 = double_to_fp (idx1 * float_increment) ;

				calc_output_single_x2 (filter->coeffs, filter->buffer, increment, base_count, base_rem, sfi0, b_cur0, sfi1, b_cur1, scale, data->data_out + filter->out_gen) ;
				filter->out_gen += 2 ;

				input_index = idx1 + inv_src_ratio ;
				rem = fmod_one (input_index) ;
				filter->b_current = sinc_advance_current (b_cur1, psf_lrint (input_index - rem), filter->b_len) ;
				input_index = rem ;
				continue ;
				} ;
			} ;

		if (!constant_ratio && filter->out_count > 0)
		{	src_ratio = state->last_ratio + filter->out_gen * (data->src_ratio - state->last_ratio) / filter->out_count ;
			inv_src_ratio = 1.0 / src_ratio ;
			float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
			increment = double_to_fp (float_increment) ;
			scale = float_increment / filter->index_inc ;
			if (increment != last_increment)
			{	base_count = max_filter_index / increment ;
				base_rem = max_filter_index - base_count * increment ;
				last_increment = increment ;
				} ;
			} ;

		start_filter_index = double_to_fp (input_index * float_increment) ;

		data->data_out [filter->out_gen] = (float) (scale *
										calc_output_single (filter, increment, start_filter_index, base_count, base_rem)) ;
		filter->out_gen ++ ;

		/* Figure out the next index. */
		input_index += inv_src_ratio ;
		rem = fmod_one (input_index) ;

		filter->b_current = sinc_advance_current (filter->b_current, psf_lrint (input_index - rem), filter->b_len) ;
		input_index = rem ;
		} ;

	state->last_position = input_index ;

	/* Save current ratio rather then target ratio. */
	state->last_ratio = src_ratio ;

	data->input_frames_used = filter->in_used / state->channels ;
	data->output_frames_gen = filter->out_gen / state->channels ;

	return SRC_ERR_NO_ERROR ;
} /* sinc_mono_vari_process */

static void
calc_output_stereo (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int base_count, increment_t base_rem, double scale, float * SINC_RESTRICT output)
{	const coeff_t * SINC_RESTRICT coeffs = filter->coeffs ;
	const float * SINC_RESTRICT buf = filter->buffer ;
	increment_t	fi_l, fi_r, r0 ;
	int			data_l, data_r, coeff_count_l, coeff_count_r, steps, n_l, n_r, common ;

	coeff_count_l = (start_filter_index <= base_rem) ? base_count : (base_count - 1) ;
	fi_l = start_filter_index + coeff_count_l * increment ;
	data_l = filter->b_current - 2 * coeff_count_l ;
	steps = 0 ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	steps = int_div_ceil (-data_l, 2) ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps * 2 ;
	}
	n_l = (fi_l >= MAKE_INCREMENT_T (0)) ? (coeff_count_l - steps + 1 + (start_filter_index >= increment ? 1 : 0)) : 0 ;

	r0 = increment - start_filter_index ;
	coeff_count_r = (r0 <= base_rem) ? base_count : (base_count - 1) ;
	fi_r = r0 + coeff_count_r * increment ;
	data_r = filter->b_current + 2 * (1 + coeff_count_r) ;
	n_r = (r0 > MAKE_INCREMENT_T (0)) ? (coeff_count_r + 1) : MAX (coeff_count_r, 1) ;

	common = MIN (n_l, n_r) ;

#if SINC_USE_SSE2
	__m128d lv = _mm_setzero_pd () ;
	__m128d rv = _mm_setzero_pd () ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			lv = _mm_add_pd (lv, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l))) ;
			rv = _mm_add_pd (rv, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r))) ;
			indx_l -= int_inc ;
			indx_r -= int_inc ;
			data_l += 2 ;
			data_r -= 2 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			lv = _mm_add_pd (lv, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l))) ;
			indx_l -= int_inc ;
			data_l += 2 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			rv = _mm_add_pd (rv, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r))) ;
			indx_r -= int_inc ;
			data_r -= 2 ;
			} ;
		}
	else
	{	for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			lv = _mm_add_pd (lv, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l))) ;
			rv = _mm_add_pd (rv, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r))) ;
			fi_l -= increment ;
			fi_r -= increment ;
			data_l += 2 ;
			data_r -= 2 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			lv = _mm_add_pd (lv, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l))) ;
			fi_l -= increment ;
			data_l += 2 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			rv = _mm_add_pd (rv, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r))) ;
			fi_r -= increment ;
			data_r -= 2 ;
			} ;
		} ;

	__m128d res = _mm_mul_pd (_mm_set1_pd (scale), _mm_add_pd (lv, rv)) ;
	__m128 out_f = _mm_cvtpd_ps (res) ;
	_mm_storel_pi ((__m64 *) output, out_f) ;
#else
	double left [2] = { 0.0, 0.0 } ;
	double right [2] = { 0.0, 0.0 } ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < common ; k++)
		{	double icl = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			double icr = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			left [0] += icl * buf [data_l] ;
			left [1] += icl * buf [data_l + 1] ;
			right [0] += icr * buf [data_r] ;
			right [1] += icr * buf [data_r + 1] ;
			indx_l -= int_inc ;
			indx_r -= int_inc ;
			data_l += 2 ;
			data_r -= 2 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			left [0] += icl * buf [data_l] ;
			left [1] += icl * buf [data_l + 1] ;
			indx_l -= int_inc ;
			data_l += 2 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			right [0] += icr * buf [data_r] ;
			right [1] += icr * buf [data_r + 1] ;
			indx_r -= int_inc ;
			data_r -= 2 ;
			} ;
		}
	else
	{	for (int k = 0 ; k < common ; k++)
		{	double icl = sinc_lerp_coeff (coeffs, fi_l) ;
			double icr = sinc_lerp_coeff (coeffs, fi_r) ;
			left [0] += icl * buf [data_l] ;
			left [1] += icl * buf [data_l + 1] ;
			right [0] += icr * buf [data_r] ;
			right [1] += icr * buf [data_r + 1] ;
			fi_l -= increment ;
			fi_r -= increment ;
			data_l += 2 ;
			data_r -= 2 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff (coeffs, fi_l) ;
			left [0] += icl * buf [data_l] ;
			left [1] += icl * buf [data_l + 1] ;
			fi_l -= increment ;
			data_l += 2 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff (coeffs, fi_r) ;
			right [0] += icr * buf [data_r] ;
			right [1] += icr * buf [data_r + 1] ;
			fi_r -= increment ;
			data_r -= 2 ;
			} ;
		} ;

	output [0] = (float) (scale * (left [0] + right [0])) ;
	output [1] = (float) (scale * (left [1] + right [1])) ;
#endif
} /* calc_output_stereo */

SRC_ERROR
sinc_stereo_vari_process (SRC_STATE *state, SRC_DATA *data)
{	SINC_FILTER *filter ;
	double		input_index, src_ratio, count, float_increment, terminate, rem, scale, inv_src_ratio ;
	increment_t	increment, start_filter_index, max_filter_index, base_rem, last_increment ;
	int			half_filter_chan_len, samples_in_hand, base_count, constant_ratio ;

	if (state->private_data == NULL)
		return SRC_ERR_NO_PRIVATE ;

	filter = (SINC_FILTER*) state->private_data ;

	/* If there is not a problem, this will be optimised out. */
	if (sizeof (filter->buffer [0]) != sizeof (data->data_in [0]))
		return SRC_ERR_SIZE_INCOMPATIBILITY ;

	filter->in_count = data->input_frames * state->channels ;
	filter->out_count = data->output_frames * state->channels ;
	filter->in_used = filter->out_gen = 0 ;

	src_ratio = state->last_ratio ;

	if (is_bad_src_ratio (src_ratio))
		return SRC_ERR_BAD_INTERNAL_STATE ;

	/* Check the sample rate ratio wrt the buffer len. */
	count = (filter->coeff_half_len + 2.0) / filter->index_inc ;
	if (MIN (state->last_ratio, data->src_ratio) < 1.0)
		count /= MIN (state->last_ratio, data->src_ratio) ;

	/* Maximum coefficientson either side of center point. */
	half_filter_chan_len = state->channels * (int) (psf_lrint (count) + 1) ;

	input_index = state->last_position ;

	rem = fmod_one (input_index) ;
	filter->b_current = sinc_advance_current (filter->b_current, 2 * psf_lrint (input_index - rem), filter->b_len) ;
	input_index = rem ;

	terminate = 1.0 / src_ratio + 1e-20 ;

	max_filter_index = int_to_fp (filter->coeff_half_len) ;
	constant_ratio = (fabs (state->last_ratio - data->src_ratio) <= 1e-10) ;
	inv_src_ratio = 1.0 / src_ratio ;
	float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
	increment = double_to_fp (float_increment) ;
	scale = float_increment / filter->index_inc ;
	base_count = max_filter_index / increment ;
	base_rem = max_filter_index - base_count * increment ;
	last_increment = increment ;

	/* Main processing loop. */
	while (filter->out_gen < filter->out_count)
	{
		/* Need to reload buffer? */
		samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;

		if (samples_in_hand <= half_filter_chan_len)
		{	if ((state->error = prepare_data (filter, state->channels, data, half_filter_chan_len)) != 0)
				return state->error ;

			samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;
			if (samples_in_hand <= half_filter_chan_len)
				break ;
			} ;

		/* This is the termination condition. */
		if (filter->b_real_end >= 0)
		{	if (filter->b_current + input_index + terminate >= filter->b_real_end)
				break ;
			} ;

		if (!constant_ratio && filter->out_count > 0)
		{	src_ratio = state->last_ratio + filter->out_gen * (data->src_ratio - state->last_ratio) / filter->out_count ;
			inv_src_ratio = 1.0 / src_ratio ;
			float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
			increment = double_to_fp (float_increment) ;
			scale = float_increment / filter->index_inc ;
			if (increment != last_increment)
			{	base_count = max_filter_index / increment ;
				base_rem = max_filter_index - base_count * increment ;
				last_increment = increment ;
				} ;
			} ;

		start_filter_index = double_to_fp (input_index * float_increment) ;

		calc_output_stereo (filter, increment, start_filter_index, base_count, base_rem, scale, data->data_out + filter->out_gen) ;
		filter->out_gen += 2 ;

		/* Figure out the next index. */
		input_index += inv_src_ratio ;
		rem = fmod_one (input_index) ;

		filter->b_current = sinc_advance_current (filter->b_current, 2 * psf_lrint (input_index - rem), filter->b_len) ;
		input_index = rem ;
		} ;

	state->last_position = input_index ;

	/* Save current ratio rather then target ratio. */
	state->last_ratio = src_ratio ;

	data->input_frames_used = filter->in_used / state->channels ;
	data->output_frames_gen = filter->out_gen / state->channels ;

	return SRC_ERR_NO_ERROR ;
} /* sinc_stereo_vari_process */

static void
calc_output_quad (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int base_count, increment_t base_rem, double scale, float * SINC_RESTRICT output)
{	const coeff_t * SINC_RESTRICT coeffs = filter->coeffs ;
	const float * SINC_RESTRICT buf = filter->buffer ;
	increment_t	fi_l, fi_r, r0 ;
	int			data_l, data_r, coeff_count_l, coeff_count_r, steps, n_l, n_r ;

	coeff_count_l = (start_filter_index <= base_rem) ? base_count : (base_count - 1) ;
	fi_l = start_filter_index + coeff_count_l * increment ;
	data_l = filter->b_current - 4 * coeff_count_l ;
	steps = 0 ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	steps = int_div_ceil (-data_l, 4) ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps * 4 ;
	}
	n_l = (fi_l >= MAKE_INCREMENT_T (0)) ? (coeff_count_l - steps + 1 + (start_filter_index >= increment ? 1 : 0)) : 0 ;

	r0 = increment - start_filter_index ;
	coeff_count_r = (r0 <= base_rem) ? base_count : (base_count - 1) ;
	fi_r = r0 + coeff_count_r * increment ;
	data_r = filter->b_current + 4 * (1 + coeff_count_r) ;
	n_r = (r0 > MAKE_INCREMENT_T (0)) ? (coeff_count_r + 1) : MAX (coeff_count_r, 1) ;

#if SINC_USE_SSE2
	__m128d l01 = _mm_setzero_pd (), l23 = _mm_setzero_pd () ;
	__m128d r01 = _mm_setzero_pd (), r23 = _mm_setzero_pd () ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;
		int common = MIN (n_l, n_r) ;

		for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			__m128d sl01, sl23, sr01, sr23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &sl01, &sl23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &sr01, &sr23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, sl01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, sl23)) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, sr01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, sr23)) ;
			indx_l -= int_inc ;
			indx_r -= int_inc ;
			data_l += 4 ;
			data_r -= 4 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			__m128d sl01, sl23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &sl01, &sl23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, sl01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, sl23)) ;
			indx_l -= int_inc ;
			data_l += 4 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			__m128d sr01, sr23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &sr01, &sr23) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, sr01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, sr23)) ;
			indx_r -= int_inc ;
			data_r -= 4 ;
			} ;
		}
	else
	{	int common = MIN (n_l, n_r) ;

		for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			__m128d sl01, sl23, sr01, sr23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &sl01, &sl23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &sr01, &sr23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, sl01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, sl23)) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, sr01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, sr23)) ;
			fi_l -= increment ;
			fi_r -= increment ;
			data_l += 4 ;
			data_r -= 4 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			__m128d sl01, sl23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &sl01, &sl23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, sl01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, sl23)) ;
			fi_l -= increment ;
			data_l += 4 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			__m128d sr01, sr23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &sr01, &sr23) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, sr01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, sr23)) ;
			fi_r -= increment ;
			data_r -= 4 ;
			} ;
		} ;

	__m128d sv = _mm_set1_pd (scale) ;
	__m128 o01 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l01, r01))) ;
	__m128 o23 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l23, r23))) ;
	_mm_storeu_ps (output, _mm_movelh_ps (o01, o23)) ;
#else
	double left [4] = { 0.0, 0.0, 0.0, 0.0 } ;
	double right [4] = { 0.0, 0.0, 0.0, 0.0 } ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			for (int ch = 0 ; ch < 4 ; ch++)
				left [ch] += icl * buf [data_l + ch] ;
			indx_l -= int_inc ;
			data_l += 4 ;
			} ;

		for (int k = 0 ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			for (int ch = 0 ; ch < 4 ; ch++)
				right [ch] += icr * buf [data_r + ch] ;
			indx_r -= int_inc ;
			data_r -= 4 ;
			} ;
		}
	else
	{	for (int k = 0 ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff (coeffs, fi_l) ;
			for (int ch = 0 ; ch < 4 ; ch++)
				left [ch] += icl * buf [data_l + ch] ;
			fi_l -= increment ;
			data_l += 4 ;
			} ;

		for (int k = 0 ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff (coeffs, fi_r) ;
			for (int ch = 0 ; ch < 4 ; ch++)
				right [ch] += icr * buf [data_r + ch] ;
			fi_r -= increment ;
			data_r -= 4 ;
			} ;
		} ;

	for (int ch = 0 ; ch < 4 ; ch++)
		output [ch] = (float) (scale * (left [ch] + right [ch])) ;
#endif
} /* calc_output_quad */

SRC_ERROR
sinc_quad_vari_process (SRC_STATE *state, SRC_DATA *data)
{	SINC_FILTER *filter ;
	double		input_index, src_ratio, count, float_increment, terminate, rem, scale, inv_src_ratio ;
	increment_t	increment, start_filter_index, max_filter_index, base_rem, last_increment ;
	int			half_filter_chan_len, samples_in_hand, base_count, constant_ratio ;

	if (state->private_data == NULL)
		return SRC_ERR_NO_PRIVATE ;

	filter = (SINC_FILTER*) state->private_data ;

	/* If there is not a problem, this will be optimised out. */
	if (sizeof (filter->buffer [0]) != sizeof (data->data_in [0]))
		return SRC_ERR_SIZE_INCOMPATIBILITY ;

	filter->in_count = data->input_frames * state->channels ;
	filter->out_count = data->output_frames * state->channels ;
	filter->in_used = filter->out_gen = 0 ;

	src_ratio = state->last_ratio ;

	if (is_bad_src_ratio (src_ratio))
		return SRC_ERR_BAD_INTERNAL_STATE ;

	/* Check the sample rate ratio wrt the buffer len. */
	count = (filter->coeff_half_len + 2.0) / filter->index_inc ;
	if (MIN (state->last_ratio, data->src_ratio) < 1.0)
		count /= MIN (state->last_ratio, data->src_ratio) ;

	/* Maximum coefficientson either side of center point. */
	half_filter_chan_len = state->channels * (int) (psf_lrint (count) + 1) ;

	input_index = state->last_position ;

	rem = fmod_one (input_index) ;
	filter->b_current = sinc_advance_current (filter->b_current, 4 * psf_lrint (input_index - rem), filter->b_len) ;
	input_index = rem ;

	terminate = 1.0 / src_ratio + 1e-20 ;

	max_filter_index = int_to_fp (filter->coeff_half_len) ;
	constant_ratio = (fabs (state->last_ratio - data->src_ratio) <= 1e-10) ;
	inv_src_ratio = 1.0 / src_ratio ;
	float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
	increment = double_to_fp (float_increment) ;
	scale = float_increment / filter->index_inc ;
	base_count = max_filter_index / increment ;
	base_rem = max_filter_index - base_count * increment ;
	last_increment = increment ;

	/* Main processing loop. */
	while (filter->out_gen < filter->out_count)
	{
		/* Need to reload buffer? */
		samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;

		if (samples_in_hand <= half_filter_chan_len)
		{	if ((state->error = prepare_data (filter, state->channels, data, half_filter_chan_len)) != 0)
				return state->error ;

			samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;
			if (samples_in_hand <= half_filter_chan_len)
				break ;
			} ;

		/* This is the termination condition. */
		if (filter->b_real_end >= 0)
		{	if (filter->b_current + input_index + terminate >= filter->b_real_end)
				break ;
			} ;

		if (!constant_ratio && filter->out_count > 0)
		{	src_ratio = state->last_ratio + filter->out_gen * (data->src_ratio - state->last_ratio) / filter->out_count ;
			inv_src_ratio = 1.0 / src_ratio ;
			float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
			increment = double_to_fp (float_increment) ;
			scale = float_increment / filter->index_inc ;
			if (increment != last_increment)
			{	base_count = max_filter_index / increment ;
				base_rem = max_filter_index - base_count * increment ;
				last_increment = increment ;
				} ;
			} ;

		start_filter_index = double_to_fp (input_index * float_increment) ;

		calc_output_quad (filter, increment, start_filter_index, base_count, base_rem, scale, data->data_out + filter->out_gen) ;
		filter->out_gen += 4 ;

		/* Figure out the next index. */
		input_index += inv_src_ratio ;
		rem = fmod_one (input_index) ;

		filter->b_current = sinc_advance_current (filter->b_current, 4 * psf_lrint (input_index - rem), filter->b_len) ;
		input_index = rem ;
		} ;

	state->last_position = input_index ;

	/* Save current ratio rather then target ratio. */
	state->last_ratio = src_ratio ;

	data->input_frames_used = filter->in_used / state->channels ;
	data->output_frames_gen = filter->out_gen / state->channels ;

	return SRC_ERR_NO_ERROR ;
} /* sinc_quad_vari_process */

static void
calc_output_hex (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int base_count, increment_t base_rem, double scale, float * SINC_RESTRICT output)
{	const coeff_t * SINC_RESTRICT coeffs = filter->coeffs ;
	const float * SINC_RESTRICT buf = filter->buffer ;
	increment_t	fi_l, fi_r, r0 ;
	int			data_l, data_r, coeff_count_l, coeff_count_r, steps, n_l, n_r ;

	coeff_count_l = (start_filter_index <= base_rem) ? base_count : (base_count - 1) ;
	fi_l = start_filter_index + coeff_count_l * increment ;
	data_l = filter->b_current - 6 * coeff_count_l ;
	steps = 0 ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	steps = int_div_ceil (-data_l, 6) ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps * 6 ;
	}
	n_l = (fi_l >= MAKE_INCREMENT_T (0)) ? (coeff_count_l - steps + 1 + (start_filter_index >= increment ? 1 : 0)) : 0 ;

	r0 = increment - start_filter_index ;
	coeff_count_r = (r0 <= base_rem) ? base_count : (base_count - 1) ;
	fi_r = r0 + coeff_count_r * increment ;
	data_r = filter->b_current + 6 * (1 + coeff_count_r) ;
	n_r = (r0 > MAKE_INCREMENT_T (0)) ? (coeff_count_r + 1) : MAX (coeff_count_r, 1) ;

#if SINC_USE_SSE2
	__m128d l01 = _mm_setzero_pd (), l23 = _mm_setzero_pd (), l45 = _mm_setzero_pd () ;
	__m128d r01 = _mm_setzero_pd (), r23 = _mm_setzero_pd (), r45 = _mm_setzero_pd () ;
	int common = MIN (n_l, n_r) ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			__m128d sl01, sl23, sr01, sr23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &sl01, &sl23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &sr01, &sr23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, sl01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, sl23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l + 4))) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, sr01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, sr23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r + 4))) ;
			indx_l -= int_inc ;
			indx_r -= int_inc ;
			data_l += 6 ;
			data_r -= 6 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			__m128d s01, s23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &s01, &s23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, s01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, s23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l + 4))) ;
			indx_l -= int_inc ;
			data_l += 6 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			__m128d s01, s23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &s01, &s23) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, s01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, s23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r + 4))) ;
			indx_r -= int_inc ;
			data_r -= 6 ;
			} ;
		}
	else
	{	for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			__m128d sl01, sl23, sr01, sr23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &sl01, &sl23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &sr01, &sr23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, sl01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, sl23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l + 4))) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, sr01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, sr23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r + 4))) ;
			fi_l -= increment ;
			fi_r -= increment ;
			data_l += 6 ;
			data_r -= 6 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			__m128d s01, s23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &s01, &s23) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, s01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, s23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, sinc_load_f32x2_as_f64x2 (buf + data_l + 4))) ;
			fi_l -= increment ;
			data_l += 6 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			__m128d s01, s23 ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &s01, &s23) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, s01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, s23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, sinc_load_f32x2_as_f64x2 (buf + data_r + 4))) ;
			fi_r -= increment ;
			data_r -= 6 ;
			} ;
		} ;

	__m128d sv = _mm_set1_pd (scale) ;
	__m128 o01 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l01, r01))) ;
	__m128 o23 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l23, r23))) ;
	__m128 o45 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l45, r45))) ;
	_mm_storeu_ps (output, _mm_movelh_ps (o01, o23)) ;
	_mm_storel_pi ((__m64 *) (output + 4), o45) ;
#else
	double left [6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 } ;
	double right [6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 } ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			for (int ch = 0 ; ch < 6 ; ch++)
				left [ch] += icl * buf [data_l + ch] ;
			indx_l -= int_inc ;
			data_l += 6 ;
			} ;

		for (int k = 0 ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			for (int ch = 0 ; ch < 6 ; ch++)
				right [ch] += icr * buf [data_r + ch] ;
			indx_r -= int_inc ;
			data_r -= 6 ;
			} ;
		}
	else
	{	for (int k = 0 ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff (coeffs, fi_l) ;
			for (int ch = 0 ; ch < 6 ; ch++)
				left [ch] += icl * buf [data_l + ch] ;
			fi_l -= increment ;
			data_l += 6 ;
			} ;

		for (int k = 0 ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff (coeffs, fi_r) ;
			for (int ch = 0 ; ch < 6 ; ch++)
				right [ch] += icr * buf [data_r + ch] ;
			fi_r -= increment ;
			data_r -= 6 ;
			} ;
		} ;

	for (int ch = 0 ; ch < 6 ; ch++)
		output [ch] = (float) (scale * (left [ch] + right [ch])) ;
#endif
} /* calc_output_hex */

SRC_ERROR
sinc_hex_vari_process (SRC_STATE *state, SRC_DATA *data)
{	SINC_FILTER *filter ;
	double		input_index, src_ratio, count, float_increment, terminate, rem, scale, inv_src_ratio ;
	increment_t	increment, start_filter_index, max_filter_index, base_rem, last_increment ;
	int			half_filter_chan_len, samples_in_hand, base_count, constant_ratio ;

	if (state->private_data == NULL)
		return SRC_ERR_NO_PRIVATE ;

	filter = (SINC_FILTER*) state->private_data ;

	/* If there is not a problem, this will be optimised out. */
	if (sizeof (filter->buffer [0]) != sizeof (data->data_in [0]))
		return SRC_ERR_SIZE_INCOMPATIBILITY ;

	filter->in_count = data->input_frames * state->channels ;
	filter->out_count = data->output_frames * state->channels ;
	filter->in_used = filter->out_gen = 0 ;

	src_ratio = state->last_ratio ;

	if (is_bad_src_ratio (src_ratio))
		return SRC_ERR_BAD_INTERNAL_STATE ;

	/* Check the sample rate ratio wrt the buffer len. */
	count = (filter->coeff_half_len + 2.0) / filter->index_inc ;
	if (MIN (state->last_ratio, data->src_ratio) < 1.0)
		count /= MIN (state->last_ratio, data->src_ratio) ;

	/* Maximum coefficientson either side of center point. */
	half_filter_chan_len = state->channels * (int) (psf_lrint (count) + 1) ;

	input_index = state->last_position ;

	rem = fmod_one (input_index) ;
	filter->b_current = sinc_advance_current (filter->b_current, 6 * psf_lrint (input_index - rem), filter->b_len) ;
	input_index = rem ;

	terminate = 1.0 / src_ratio + 1e-20 ;

	max_filter_index = int_to_fp (filter->coeff_half_len) ;
	constant_ratio = (fabs (state->last_ratio - data->src_ratio) <= 1e-10) ;
	inv_src_ratio = 1.0 / src_ratio ;
	float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
	increment = double_to_fp (float_increment) ;
	scale = float_increment / filter->index_inc ;
	base_count = max_filter_index / increment ;
	base_rem = max_filter_index - base_count * increment ;
	last_increment = increment ;

	/* Main processing loop. */
	while (filter->out_gen < filter->out_count)
	{
		/* Need to reload buffer? */
		samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;

		if (samples_in_hand <= half_filter_chan_len)
		{	if ((state->error = prepare_data (filter, state->channels, data, half_filter_chan_len)) != 0)
				return state->error ;

			samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;
			if (samples_in_hand <= half_filter_chan_len)
				break ;
			} ;

		/* This is the termination condition. */
		if (filter->b_real_end >= 0)
		{	if (filter->b_current + input_index + terminate >= filter->b_real_end)
				break ;
			} ;

		if (!constant_ratio && filter->out_count > 0)
		{	src_ratio = state->last_ratio + filter->out_gen * (data->src_ratio - state->last_ratio) / filter->out_count ;
			inv_src_ratio = 1.0 / src_ratio ;
			float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
			increment = double_to_fp (float_increment) ;
			scale = float_increment / filter->index_inc ;
			if (increment != last_increment)
			{	base_count = max_filter_index / increment ;
				base_rem = max_filter_index - base_count * increment ;
				last_increment = increment ;
				} ;
			} ;

		start_filter_index = double_to_fp (input_index * float_increment) ;

		calc_output_hex (filter, increment, start_filter_index, base_count, base_rem, scale, data->data_out + filter->out_gen) ;
		filter->out_gen += 6 ;

		/* Figure out the next index. */
		input_index += inv_src_ratio ;
		rem = fmod_one (input_index) ;

		filter->b_current = sinc_advance_current (filter->b_current, 6 * psf_lrint (input_index - rem), filter->b_len) ;
		input_index = rem ;
		} ;

	state->last_position = input_index ;

	/* Save current ratio rather then target ratio. */
	state->last_ratio = src_ratio ;

	data->input_frames_used = filter->in_used / state->channels ;
	data->output_frames_gen = filter->out_gen / state->channels ;

	return SRC_ERR_NO_ERROR ;
} /* sinc_hex_vari_process */

static void
calc_output_oct (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int base_count, increment_t base_rem, double scale, float * SINC_RESTRICT output)
{	const coeff_t * SINC_RESTRICT coeffs = filter->coeffs ;
	const float * SINC_RESTRICT buf = filter->buffer ;
	increment_t	fi_l, fi_r, r0 ;
	int			data_l, data_r, coeff_count_l, coeff_count_r, steps, n_l, n_r ;

	coeff_count_l = (start_filter_index <= base_rem) ? base_count : (base_count - 1) ;
	fi_l = start_filter_index + coeff_count_l * increment ;
	data_l = filter->b_current - 8 * coeff_count_l ;
	steps = 0 ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	steps = int_div_ceil (-data_l, 8) ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps * 8 ;
	}
	n_l = (fi_l >= MAKE_INCREMENT_T (0)) ? (coeff_count_l - steps + 1 + (start_filter_index >= increment ? 1 : 0)) : 0 ;

	r0 = increment - start_filter_index ;
	coeff_count_r = (r0 <= base_rem) ? base_count : (base_count - 1) ;
	fi_r = r0 + coeff_count_r * increment ;
	data_r = filter->b_current + 8 * (1 + coeff_count_r) ;
	n_r = (r0 > MAKE_INCREMENT_T (0)) ? (coeff_count_r + 1) : MAX (coeff_count_r, 1) ;

#if SINC_USE_SSE2
	__m128d l01 = _mm_setzero_pd (), l23 = _mm_setzero_pd (), l45 = _mm_setzero_pd (), l67 = _mm_setzero_pd () ;
	__m128d r01 = _mm_setzero_pd (), r23 = _mm_setzero_pd (), r45 = _mm_setzero_pd (), r67 = _mm_setzero_pd () ;
	int common = MIN (n_l, n_r) ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			__m128d s01, s23, s45, s67 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_l + 4, &s45, &s67) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, s01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, s23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, s45)) ;
			l67 = _mm_add_pd (l67, _mm_mul_pd (icl, s67)) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r + 4, &s45, &s67) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, s01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, s23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, s45)) ;
			r67 = _mm_add_pd (r67, _mm_mul_pd (icr, s67)) ;
			indx_l -= int_inc ;
			indx_r -= int_inc ;
			data_l += 8 ;
			data_r -= 8 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l)) ;
			__m128d s01, s23, s45, s67 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_l + 4, &s45, &s67) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, s01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, s23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, s45)) ;
			l67 = _mm_add_pd (l67, _mm_mul_pd (icl, s67)) ;
			indx_l -= int_inc ;
			data_l += 8 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r)) ;
			__m128d s01, s23, s45, s67 ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r + 4, &s45, &s67) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, s01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, s23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, s45)) ;
			r67 = _mm_add_pd (r67, _mm_mul_pd (icr, s67)) ;
			indx_r -= int_inc ;
			data_r -= 8 ;
			} ;
		}
	else
	{	for (int k = 0 ; k < common ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			__m128d s01, s23, s45, s67 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_l + 4, &s45, &s67) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, s01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, s23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, s45)) ;
			l67 = _mm_add_pd (l67, _mm_mul_pd (icl, s67)) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r + 4, &s45, &s67) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, s01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, s23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, s45)) ;
			r67 = _mm_add_pd (r67, _mm_mul_pd (icr, s67)) ;
			fi_l -= increment ;
			fi_r -= increment ;
			data_l += 8 ;
			data_r -= 8 ;
			} ;

		for (int k = common ; k < n_l ; k++)
		{	__m128d icl = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_l)) ;
			__m128d s01, s23, s45, s67 ;
			sinc_load_f32x4_as_f64x2 (buf + data_l, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_l + 4, &s45, &s67) ;
			l01 = _mm_add_pd (l01, _mm_mul_pd (icl, s01)) ;
			l23 = _mm_add_pd (l23, _mm_mul_pd (icl, s23)) ;
			l45 = _mm_add_pd (l45, _mm_mul_pd (icl, s45)) ;
			l67 = _mm_add_pd (l67, _mm_mul_pd (icl, s67)) ;
			fi_l -= increment ;
			data_l += 8 ;
			} ;

		for (int k = common ; k < n_r ; k++)
		{	__m128d icr = _mm_set1_pd (sinc_lerp_coeff (coeffs, fi_r)) ;
			__m128d s01, s23, s45, s67 ;
			sinc_load_f32x4_as_f64x2 (buf + data_r, &s01, &s23) ;
			sinc_load_f32x4_as_f64x2 (buf + data_r + 4, &s45, &s67) ;
			r01 = _mm_add_pd (r01, _mm_mul_pd (icr, s01)) ;
			r23 = _mm_add_pd (r23, _mm_mul_pd (icr, s23)) ;
			r45 = _mm_add_pd (r45, _mm_mul_pd (icr, s45)) ;
			r67 = _mm_add_pd (r67, _mm_mul_pd (icr, s67)) ;
			fi_r -= increment ;
			data_r -= 8 ;
			} ;
		} ;

	__m128d sv = _mm_set1_pd (scale) ;
	__m128 o01 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l01, r01))) ;
	__m128 o23 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l23, r23))) ;
	__m128 o45 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l45, r45))) ;
	__m128 o67 = _mm_cvtpd_ps (_mm_mul_pd (sv, _mm_add_pd (l67, r67))) ;
	_mm_storeu_ps (output, _mm_movelh_ps (o01, o23)) ;
	_mm_storeu_ps (output + 4, _mm_movelh_ps (o45, o67)) ;
#else
	double left [8] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 } ;
	double right [8] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 } ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;

		for (int k = 0 ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			for (int ch = 0 ; ch < 8 ; ch++)
				left [ch] += icl * buf [data_l + ch] ;
			indx_l -= int_inc ;
			data_l += 8 ;
			} ;

		for (int k = 0 ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			for (int ch = 0 ; ch < 8 ; ch++)
				right [ch] += icr * buf [data_r + ch] ;
			indx_r -= int_inc ;
			data_r -= 8 ;
			} ;
		}
	else
	{	for (int k = 0 ; k < n_l ; k++)
		{	double icl = sinc_lerp_coeff (coeffs, fi_l) ;
			for (int ch = 0 ; ch < 8 ; ch++)
				left [ch] += icl * buf [data_l + ch] ;
			fi_l -= increment ;
			data_l += 8 ;
			} ;

		for (int k = 0 ; k < n_r ; k++)
		{	double icr = sinc_lerp_coeff (coeffs, fi_r) ;
			for (int ch = 0 ; ch < 8 ; ch++)
				right [ch] += icr * buf [data_r + ch] ;
			fi_r -= increment ;
			data_r -= 8 ;
			} ;
		} ;

	for (int ch = 0 ; ch < 8 ; ch++)
		output [ch] = (float) (scale * (left [ch] + right [ch])) ;
#endif
} /* calc_output_oct */

static SRC_ERROR
sinc_oct_vari_process (SRC_STATE *state, SRC_DATA *data)
{	SINC_FILTER *filter ;
	double		input_index, src_ratio, count, float_increment, terminate, rem, scale, inv_src_ratio ;
	increment_t	increment, start_filter_index, max_filter_index, base_rem, last_increment ;
	int			half_filter_chan_len, samples_in_hand, base_count, constant_ratio ;

	if (state->private_data == NULL)
		return SRC_ERR_NO_PRIVATE ;

	filter = (SINC_FILTER*) state->private_data ;

	/* If there is not a problem, this will be optimised out. */
	if (sizeof (filter->buffer [0]) != sizeof (data->data_in [0]))
		return SRC_ERR_SIZE_INCOMPATIBILITY ;

	filter->in_count = data->input_frames * state->channels ;
	filter->out_count = data->output_frames * state->channels ;
	filter->in_used = filter->out_gen = 0 ;

	src_ratio = state->last_ratio ;

	if (is_bad_src_ratio (src_ratio))
		return SRC_ERR_BAD_INTERNAL_STATE ;

	/* Check the sample rate ratio wrt the buffer len. */
	count = (filter->coeff_half_len + 2.0) / filter->index_inc ;
	if (MIN (state->last_ratio, data->src_ratio) < 1.0)
		count /= MIN (state->last_ratio, data->src_ratio) ;

	/* Maximum coefficientson either side of center point. */
	half_filter_chan_len = state->channels * (int) (psf_lrint (count) + 1) ;

	input_index = state->last_position ;

	rem = fmod_one (input_index) ;
	filter->b_current = sinc_advance_current (filter->b_current, 8 * psf_lrint (input_index - rem), filter->b_len) ;
	input_index = rem ;

	terminate = 1.0 / src_ratio + 1e-20 ;

	max_filter_index = int_to_fp (filter->coeff_half_len) ;
	constant_ratio = (fabs (state->last_ratio - data->src_ratio) <= 1e-10) ;
	inv_src_ratio = 1.0 / src_ratio ;
	float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
	increment = double_to_fp (float_increment) ;
	scale = float_increment / filter->index_inc ;
	base_count = max_filter_index / increment ;
	base_rem = max_filter_index - base_count * increment ;
	last_increment = increment ;

	/* Main processing loop. */
	while (filter->out_gen < filter->out_count)
	{
		/* Need to reload buffer? */
		samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;

		if (samples_in_hand <= half_filter_chan_len)
		{	if ((state->error = prepare_data (filter, state->channels, data, half_filter_chan_len)) != 0)
				return state->error ;

			samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;
			if (samples_in_hand <= half_filter_chan_len)
				break ;
			} ;

		/* This is the termination condition. */
		if (filter->b_real_end >= 0)
		{	if (filter->b_current + input_index + terminate >= filter->b_real_end)
				break ;
			} ;

		if (!constant_ratio && filter->out_count > 0)
		{	src_ratio = state->last_ratio + filter->out_gen * (data->src_ratio - state->last_ratio) / filter->out_count ;
			inv_src_ratio = 1.0 / src_ratio ;
			float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
			increment = double_to_fp (float_increment) ;
			scale = float_increment / filter->index_inc ;
			if (increment != last_increment)
			{	base_count = max_filter_index / increment ;
				base_rem = max_filter_index - base_count * increment ;
				last_increment = increment ;
				} ;
			} ;

		start_filter_index = double_to_fp (input_index * float_increment) ;

		calc_output_oct (filter, increment, start_filter_index, base_count, base_rem, scale, data->data_out + filter->out_gen) ;
		filter->out_gen += 8 ;

		/* Figure out the next index. */
		input_index += inv_src_ratio ;
		rem = fmod_one (input_index) ;

		filter->b_current = sinc_advance_current (filter->b_current, 8 * psf_lrint (input_index - rem), filter->b_len) ;
		input_index = rem ;
		} ;

	state->last_position = input_index ;

	/* Save current ratio rather then target ratio. */
	state->last_ratio = src_ratio ;

	data->input_frames_used = filter->in_used / state->channels ;
	data->output_frames_gen = filter->out_gen / state->channels ;

	return SRC_ERR_NO_ERROR ;
} /* sinc_oct_vari_process */

static void
calc_output_multi (SINC_FILTER *filter, increment_t increment, increment_t start_filter_index, int base_count, increment_t base_rem, int channels, double scale, float * SINC_RESTRICT output)
{	const coeff_t * SINC_RESTRICT coeffs = filter->coeffs ;
	const float * SINC_RESTRICT buf = filter->buffer ;
	double * SINC_RESTRICT left = filter->left_calc ;
	double * SINC_RESTRICT right = filter->right_calc ;
	increment_t	fi_l, fi_r, r0 ;
	int			data_l, data_r, coeff_count_l, coeff_count_r, steps, n_l, n_r, common ;

	coeff_count_l = (start_filter_index <= base_rem) ? base_count : (base_count - 1) ;
	fi_l = start_filter_index + coeff_count_l * increment ;
	data_l = filter->b_current - channels * coeff_count_l ;
	steps = 0 ;

	if (data_l < 0) /* Avoid underflow access to filter->buffer. */
	{	steps = int_div_ceil (-data_l, channels) ;
		assert (steps <= int_div_ceil (fi_l, increment)) ;
		fi_l -= increment * steps ;
		data_l += steps * channels ;
	}
	n_l = (fi_l >= MAKE_INCREMENT_T (0)) ? (coeff_count_l - steps + 1 + (start_filter_index >= increment ? 1 : 0)) : 0 ;

	r0 = increment - start_filter_index ;
	coeff_count_r = (r0 <= base_rem) ? base_count : (base_count - 1) ;
	fi_r = r0 + coeff_count_r * increment ;
	data_r = filter->b_current + channels * (1 + coeff_count_r) ;
	n_r = (r0 > MAKE_INCREMENT_T (0)) ? (coeff_count_r + 1) : MAX (coeff_count_r, 1) ;

	memset (left, 0, sizeof (left [0]) * channels) ;
	memset (right, 0, sizeof (right [0]) * channels) ;
	common = MIN (n_l, n_r) ;

	if (fp_fraction_part (increment) == 0)
	{	int int_inc = fp_to_int (increment) ;
		double frac_l = (n_l > 0) ? fp_to_double (fi_l) : 0.0 ;
		double frac_r = fp_to_double (fi_r) ;
		int indx_l = fp_to_int (fi_l) ;
		int indx_r = fp_to_int (fi_r) ;
		int k = 0 ;

		for ( ; k + 3 < common ; k += 4)
		{	double icl0 = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			double icl1 = sinc_lerp_coeff_const_frac (coeffs, indx_l - int_inc, frac_l) ;
			double icl2 = sinc_lerp_coeff_const_frac (coeffs, indx_l - 2 * int_inc, frac_l) ;
			double icl3 = sinc_lerp_coeff_const_frac (coeffs, indx_l - 3 * int_inc, frac_l) ;
			const float * SINC_RESTRICT bl0 = buf + data_l ;
			const float * SINC_RESTRICT bl1 = bl0 + channels ;
			const float * SINC_RESTRICT bl2 = bl1 + channels ;
			const float * SINC_RESTRICT bl3 = bl2 + channels ;
			for (int ch = 0 ; ch < channels ; ch++)
			{	double acc = left [ch] ;
				acc += icl0 * bl0 [ch] ;
				acc += icl1 * bl1 [ch] ;
				acc += icl2 * bl2 [ch] ;
				acc += icl3 * bl3 [ch] ;
				left [ch] = acc ;
				} ;

			double icr0 = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			double icr1 = sinc_lerp_coeff_const_frac (coeffs, indx_r - int_inc, frac_r) ;
			double icr2 = sinc_lerp_coeff_const_frac (coeffs, indx_r - 2 * int_inc, frac_r) ;
			double icr3 = sinc_lerp_coeff_const_frac (coeffs, indx_r - 3 * int_inc, frac_r) ;
			const float * SINC_RESTRICT br0 = buf + data_r ;
			const float * SINC_RESTRICT br1 = br0 - channels ;
			const float * SINC_RESTRICT br2 = br1 - channels ;
			const float * SINC_RESTRICT br3 = br2 - channels ;
			for (int ch = 0 ; ch < channels ; ch++)
			{	double acc = right [ch] ;
				acc += icr0 * br0 [ch] ;
				acc += icr1 * br1 [ch] ;
				acc += icr2 * br2 [ch] ;
				acc += icr3 * br3 [ch] ;
				right [ch] = acc ;
				} ;

			indx_l -= 4 * int_inc ;
			indx_r -= 4 * int_inc ;
			data_l += 4 * channels ;
			data_r -= 4 * channels ;
			} ;

		for ( ; k < common ; k++)
		{	double icl = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			double icr = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			const float * SINC_RESTRICT bl = buf + data_l ;
			const float * SINC_RESTRICT br = buf + data_r ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] += icl * bl [ch] ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] += icr * br [ch] ;
			indx_l -= int_inc ;
			indx_r -= int_inc ;
			data_l += channels ;
			data_r -= channels ;
			} ;

		for (int m = common ; m < n_l ; m++)
		{	double icl = sinc_lerp_coeff_const_frac (coeffs, indx_l, frac_l) ;
			const float * SINC_RESTRICT bl = buf + data_l ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] += icl * bl [ch] ;
			indx_l -= int_inc ;
			data_l += channels ;
			} ;

		for (int m = common ; m < n_r ; m++)
		{	double icr = sinc_lerp_coeff_const_frac (coeffs, indx_r, frac_r) ;
			const float * SINC_RESTRICT br = buf + data_r ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] += icr * br [ch] ;
			indx_r -= int_inc ;
			data_r -= channels ;
			} ;
		}
	else
	{	int k = 0 ;

		for ( ; k + 3 < common ; k += 4)
		{	double icl0 = sinc_lerp_coeff (coeffs, fi_l) ;
			double icl1 = sinc_lerp_coeff (coeffs, fi_l - increment) ;
			double icl2 = sinc_lerp_coeff (coeffs, fi_l - 2 * increment) ;
			double icl3 = sinc_lerp_coeff (coeffs, fi_l - 3 * increment) ;
			const float * SINC_RESTRICT bl0 = buf + data_l ;
			const float * SINC_RESTRICT bl1 = bl0 + channels ;
			const float * SINC_RESTRICT bl2 = bl1 + channels ;
			const float * SINC_RESTRICT bl3 = bl2 + channels ;
			for (int ch = 0 ; ch < channels ; ch++)
			{	double acc = left [ch] ;
				acc += icl0 * bl0 [ch] ;
				acc += icl1 * bl1 [ch] ;
				acc += icl2 * bl2 [ch] ;
				acc += icl3 * bl3 [ch] ;
				left [ch] = acc ;
				} ;

			double icr0 = sinc_lerp_coeff (coeffs, fi_r) ;
			double icr1 = sinc_lerp_coeff (coeffs, fi_r - increment) ;
			double icr2 = sinc_lerp_coeff (coeffs, fi_r - 2 * increment) ;
			double icr3 = sinc_lerp_coeff (coeffs, fi_r - 3 * increment) ;
			const float * SINC_RESTRICT br0 = buf + data_r ;
			const float * SINC_RESTRICT br1 = br0 - channels ;
			const float * SINC_RESTRICT br2 = br1 - channels ;
			const float * SINC_RESTRICT br3 = br2 - channels ;
			for (int ch = 0 ; ch < channels ; ch++)
			{	double acc = right [ch] ;
				acc += icr0 * br0 [ch] ;
				acc += icr1 * br1 [ch] ;
				acc += icr2 * br2 [ch] ;
				acc += icr3 * br3 [ch] ;
				right [ch] = acc ;
				} ;

			fi_l -= 4 * increment ;
			fi_r -= 4 * increment ;
			data_l += 4 * channels ;
			data_r -= 4 * channels ;
			} ;

		for ( ; k < common ; k++)
		{	double icl = sinc_lerp_coeff (coeffs, fi_l) ;
			double icr = sinc_lerp_coeff (coeffs, fi_r) ;
			const float * SINC_RESTRICT bl = buf + data_l ;
			const float * SINC_RESTRICT br = buf + data_r ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] += icl * bl [ch] ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] += icr * br [ch] ;
			fi_l -= increment ;
			fi_r -= increment ;
			data_l += channels ;
			data_r -= channels ;
			} ;

		for (int m = common ; m < n_l ; m++)
		{	double icl = sinc_lerp_coeff (coeffs, fi_l) ;
			const float * SINC_RESTRICT bl = buf + data_l ;
			for (int ch = 0 ; ch < channels ; ch++)
				left [ch] += icl * bl [ch] ;
			fi_l -= increment ;
			data_l += channels ;
			} ;

		for (int m = common ; m < n_r ; m++)
		{	double icr = sinc_lerp_coeff (coeffs, fi_r) ;
			const float * SINC_RESTRICT br = buf + data_r ;
			for (int ch = 0 ; ch < channels ; ch++)
				right [ch] += icr * br [ch] ;
			fi_r -= increment ;
			data_r -= channels ;
			} ;
		} ;

	for (int ch = 0 ; ch < channels ; ch++)
		output [ch] = (float) (scale * (left [ch] + right [ch])) ;

	return ;
} /* calc_output_multi */

static SRC_ERROR
sinc_multichan_vari_process (SRC_STATE *state, SRC_DATA *data)
{	SINC_FILTER *filter ;
	double		input_index, src_ratio, count, float_increment, terminate, rem, scale, inv_src_ratio ;
	increment_t	increment, start_filter_index, max_filter_index, base_rem, last_increment ;
	int			half_filter_chan_len, samples_in_hand, base_count, constant_ratio ;

	if (state->private_data == NULL)
		return SRC_ERR_NO_PRIVATE ;

	filter = (SINC_FILTER*) state->private_data ;

	/* If there is not a problem, this will be optimised out. */
	if (sizeof (filter->buffer [0]) != sizeof (data->data_in [0]))
		return SRC_ERR_SIZE_INCOMPATIBILITY ;

	filter->in_count = data->input_frames * state->channels ;
	filter->out_count = data->output_frames * state->channels ;
	filter->in_used = filter->out_gen = 0 ;

	src_ratio = state->last_ratio ;

	if (is_bad_src_ratio (src_ratio))
		return SRC_ERR_BAD_INTERNAL_STATE ;

	/* Check the sample rate ratio wrt the buffer len. */
	count = (filter->coeff_half_len + 2.0) / filter->index_inc ;
	if (MIN (state->last_ratio, data->src_ratio) < 1.0)
		count /= MIN (state->last_ratio, data->src_ratio) ;

	/* Maximum coefficientson either side of center point. */
	half_filter_chan_len = state->channels * (int) (psf_lrint (count) + 1) ;

	input_index = state->last_position ;

	rem = fmod_one (input_index) ;
	filter->b_current = sinc_advance_current (filter->b_current, state->channels * psf_lrint (input_index - rem), filter->b_len) ;
	input_index = rem ;

	terminate = 1.0 / src_ratio + 1e-20 ;

	max_filter_index = int_to_fp (filter->coeff_half_len) ;
	constant_ratio = (fabs (state->last_ratio - data->src_ratio) <= 1e-10) ;
	inv_src_ratio = 1.0 / src_ratio ;
	float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
	increment = double_to_fp (float_increment) ;
	scale = float_increment / filter->index_inc ;
	base_count = max_filter_index / increment ;
	base_rem = max_filter_index - base_count * increment ;
	last_increment = increment ;

	/* Main processing loop. */
	while (filter->out_gen < filter->out_count)
	{
		/* Need to reload buffer? */
		samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;

		if (samples_in_hand <= half_filter_chan_len)
		{	if ((state->error = prepare_data (filter, state->channels, data, half_filter_chan_len)) != 0)
				return state->error ;

			samples_in_hand = sinc_samples_in_hand (filter->b_end, filter->b_current, filter->b_len) ;
			if (samples_in_hand <= half_filter_chan_len)
				break ;
			} ;

		/* This is the termination condition. */
		if (filter->b_real_end >= 0)
		{	if (filter->b_current + input_index + terminate >= filter->b_real_end)
				break ;
			} ;

		if (!constant_ratio && filter->out_count > 0)
		{	src_ratio = state->last_ratio + filter->out_gen * (data->src_ratio - state->last_ratio) / filter->out_count ;
			inv_src_ratio = 1.0 / src_ratio ;
			float_increment = filter->index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
			increment = double_to_fp (float_increment) ;
			scale = float_increment / filter->index_inc ;
			if (increment != last_increment)
			{	base_count = max_filter_index / increment ;
				base_rem = max_filter_index - base_count * increment ;
				last_increment = increment ;
				} ;
			} ;

		start_filter_index = double_to_fp (input_index * float_increment) ;

		calc_output_multi (filter, increment, start_filter_index, base_count, base_rem, state->channels, scale, data->data_out + filter->out_gen) ;
		filter->out_gen += state->channels ;

		/* Figure out the next index. */
		input_index += inv_src_ratio ;
		rem = fmod_one (input_index) ;

		filter->b_current = sinc_advance_current (filter->b_current, state->channels * psf_lrint (input_index - rem), filter->b_len) ;
		input_index = rem ;
		} ;

	state->last_position = input_index ;

	/* Save current ratio rather then target ratio. */
	state->last_ratio = src_ratio ;

	data->input_frames_used = filter->in_used / state->channels ;
	data->output_frames_gen = filter->out_gen / state->channels ;

	return SRC_ERR_NO_ERROR ;
} /* sinc_multichan_vari_process */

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
