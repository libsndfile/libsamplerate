/*
** Copyright (c) 2002-2016, Erik de Castro Lopo <erikd@mega-nerd.com>
** All rights reserved.
**
** This code is released under 2-clause BSD license. Please see the
** file at : https://github.com/libsndfile/libsamplerate/blob/master/COPYING
*/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <assert.h>

#if (HAVE_FFTW3)
#include <fftw3.h>
#else
static inline void
fftw_cleanup (void)
{	return ;
}
#endif

#include <samplerate.h>

#include "util.h"
#define	BUFFER_LEN		50000
#define	BLOCK_LEN		(12)

#define	MAX_CHANNELS	10

static void simple_test (int converter, int channel_count, double target_snr) ;
static void process_test (int converter, int channel_count, double target_snr) ;
static void callback_test (int converter, int channel_count, double target_snr) ;
static void sinc_channel_parity_test (int converter) ;

int
main (void)
{	double target ;
	int k ;

	puts ("\n    Zero Order Hold interpolator :") ;
	target = 38.0 ;
	for (k = 1 ; k <= 3 ; k++)
	{	simple_test		(SRC_ZERO_ORDER_HOLD, k, target) ;
		process_test	(SRC_ZERO_ORDER_HOLD, k, target) ;
		callback_test	(SRC_ZERO_ORDER_HOLD, k, target) ;
		} ;

	puts ("\n    Linear interpolator :") ;
	target = 79.0 ;
	for (k = 1 ; k <= 3 ; k++)
	{	simple_test		(SRC_LINEAR, k, target) ;
		process_test	(SRC_LINEAR, k, target) ;
		callback_test	(SRC_LINEAR, k, target) ;
		} ;

#ifdef ENABLE_SINC_FAST_CONVERTER
	puts ("\n    Sinc interpolator :") ;
	target = 100.0 ;
	for (k = 1 ; k <= MAX_CHANNELS ; k++)
	{	simple_test		(SRC_SINC_FASTEST, k, target) ;
		process_test	(SRC_SINC_FASTEST, k, target) ;
		callback_test	(SRC_SINC_FASTEST, k, target) ;
		} ;
	sinc_channel_parity_test (SRC_SINC_FASTEST) ;
#endif
#ifdef ENABLE_SINC_MEDIUM_CONVERTER
	sinc_channel_parity_test (SRC_SINC_MEDIUM_QUALITY) ;
#endif
#ifdef ENABLE_SINC_BEST_CONVERTER
	sinc_channel_parity_test (SRC_SINC_BEST_QUALITY) ;
#endif

	fftw_cleanup () ;
	puts ("") ;

	return 0 ;
} /* main */

/*==============================================================================
*/

static float input_serial		[BUFFER_LEN * MAX_CHANNELS] ;
static float input_interleaved	[BUFFER_LEN * MAX_CHANNELS] ;
static float output_interleaved	[BUFFER_LEN * MAX_CHANNELS] ;
static float output_serial		[BUFFER_LEN * MAX_CHANNELS] ;

static void
simple_test (int converter, int channel_count, double target_snr)
{	SRC_DATA	src_data ;

	double	freq, snr ;
	int		ch, error, frames ;

	printf ("\t%-22s (%2d channel%c) ............ ", "simple_test", channel_count, channel_count > 1 ? 's' : ' ') ;
	fflush (stdout) ;

	assert (channel_count <= MAX_CHANNELS) ;

	memset (input_serial, 0, sizeof (input_serial)) ;
	memset (input_interleaved, 0, sizeof (input_interleaved)) ;
	memset (output_interleaved, 0, sizeof (output_interleaved)) ;
	memset (output_serial, 0, sizeof (output_serial)) ;

	frames = BUFFER_LEN ;

	/* Calculate channel_count separate windowed sine waves. */
	for (ch = 0 ; ch < channel_count ; ch++)
	{	freq = (200.0 + 33.333333333 * ch) / 44100.0 ;
		gen_windowed_sines (1, &freq, 1.0, input_serial + ch * frames, frames) ;
		} ;

	/* Interleave the data in preparation for SRC. */
	interleave_data (input_serial, input_interleaved, frames, channel_count) ;

	/* Choose a converstion ratio <= 1.0. */
	src_data.src_ratio = 0.95 ;

	src_data.data_in = input_interleaved ;
	src_data.input_frames = frames ;

	src_data.data_out = output_interleaved ;
	src_data.output_frames = frames ;

	if ((error = src_simple (&src_data, converter, channel_count)))
	{	printf ("\n\nLine %d : %s\n\n", __LINE__, src_strerror (error)) ;
		exit (1) ;
		} ;

	if (fabs (src_data.output_frames_gen - src_data.src_ratio * src_data.input_frames) > 2)
	{	printf ("\n\nLine %d : bad output data length %ld should be %d.\n", __LINE__,
					src_data.output_frames_gen, (int) floor (src_data.src_ratio * src_data.input_frames)) ;
		printf ("\tsrc_ratio  : %.4f\n", src_data.src_ratio) ;
		printf ("\tinput_len  : %ld\n", src_data.input_frames) ;
		printf ("\toutput_len : %ld\n\n", src_data.output_frames_gen) ;
		exit (1) ;
		} ;

	/* De-interleave data so SNR can be calculated for each channel. */
	deinterleave_data (output_interleaved, output_serial, frames, channel_count) ;

	for (ch = 0 ; ch < channel_count ; ch++)
	{	snr = calculate_snr (output_serial + ch * frames, frames, 1) ;
		if (snr < target_snr)
		{	printf ("\n\nLine %d: channel %d snr %f should be %f\n", __LINE__, ch, snr, target_snr) ;
			save_oct_float ("output.dat", input_serial, channel_count * frames, output_serial, channel_count * frames) ;
			exit (1) ;
			} ;
		} ;

	puts ("ok") ;

	return ;
} /* simple_test */

/*==============================================================================
*/

static void
process_test (int converter, int channel_count, double target_snr)
{	SRC_STATE	*src_state ;
	SRC_DATA	src_data ;

	double	freq, snr ;
	int		ch, error, frames, current_in, current_out ;

	printf ("\t%-22s (%2d channel%c) ............ ", "process_test", channel_count, channel_count > 1 ? 's' : ' ') ;
	fflush (stdout) ;

	assert (channel_count <= MAX_CHANNELS) ;

	memset (input_serial, 0, sizeof (input_serial)) ;
	memset (input_interleaved, 0, sizeof (input_interleaved)) ;
	memset (output_interleaved, 0, sizeof (output_interleaved)) ;
	memset (output_serial, 0, sizeof (output_serial)) ;

	frames = BUFFER_LEN ;

	/* Calculate channel_count separate windowed sine waves. */
	for (ch = 0 ; ch < channel_count ; ch++)
	{	freq = (400.0 + 11.333333333 * ch) / 44100.0 ;
		gen_windowed_sines (1, &freq, 1.0, input_serial + ch * frames, frames) ;
		} ;

	/* Interleave the data in preparation for SRC. */
	interleave_data (input_serial, input_interleaved, frames, channel_count) ;

	/* Perform sample rate conversion. */
	if ((src_state = src_new (converter, channel_count, &error)) == NULL)
	{	printf ("\n\nLine %d : src_new() failed : %s\n\n", __LINE__, src_strerror (error)) ;
		exit (1) ;
		} ;

	src_data.end_of_input = 0 ; /* Set this later. */

	/* Choose a converstion ratio < 1.0. */
	src_data.src_ratio = 0.95 ;

	src_data.data_in = input_interleaved ;
	src_data.data_out = output_interleaved ;

	current_in = current_out = 0 ;

	while (1)
	{	src_data.input_frames	= MAX (MIN (BLOCK_LEN, frames - current_in), 0) ;
		src_data.output_frames	= MAX (MIN (BLOCK_LEN, frames - current_out), 0) ;

		if ((error = src_process (src_state, &src_data)))
		{	printf ("\n\nLine %d : %s\n\n", __LINE__, src_strerror (error)) ;
			exit (1) ;
			} ;

		if (src_data.end_of_input && src_data.output_frames_gen == 0)
			break ;

		current_in	+= src_data.input_frames_used ;
		current_out += src_data.output_frames_gen ;

		src_data.data_in	+= src_data.input_frames_used * channel_count ;
		src_data.data_out	+= src_data.output_frames_gen * channel_count ;

		src_data.end_of_input = (current_in >= frames) ? 1 : 0 ;
		} ;

	src_state = src_delete (src_state) ;

	if (fabs (current_out - src_data.src_ratio * current_in) > 2)
	{	printf ("\n\nLine %d : bad output data length %d should be %d.\n", __LINE__,
					current_out, (int) floor (src_data.src_ratio * current_in)) ;
		printf ("\tsrc_ratio  : %.4f\n", src_data.src_ratio) ;
		printf ("\tinput_len  : %d\n", frames) ;
		printf ("\toutput_len : %d\n\n", current_out) ;
		exit (1) ;
		} ;

	/* De-interleave data so SNR can be calculated for each channel. */
	deinterleave_data (output_interleaved, output_serial, frames, channel_count) ;

	for (ch = 0 ; ch < channel_count ; ch++)
	{	snr = calculate_snr (output_serial + ch * frames, frames, 1) ;
		if (snr < target_snr)
		{	printf ("\n\nLine %d: channel %d snr %f should be %f\n", __LINE__, ch, snr, target_snr) ;
			save_oct_float ("output.dat", input_serial, channel_count * frames, output_serial, channel_count * frames) ;
			exit (1) ;
			} ;
		} ;

	puts ("ok") ;

	return ;
} /* process_test */

/*==============================================================================
*/

typedef struct
{	int channels ;
	long total_frames ;
	long current_frame ;
	float *data ;
} TEST_CB_DATA ;

static long
test_callback_func (void *cb_data, float **data)
{	TEST_CB_DATA *pcb_data ;

	long frames ;

	if ((pcb_data = cb_data) == NULL)
		return 0 ;

	if (data == NULL)
		return 0 ;

	*data = pcb_data->data + (pcb_data->current_frame * pcb_data->channels) ;

	if (pcb_data->total_frames - pcb_data->current_frame < BLOCK_LEN)
		frames = pcb_data->total_frames - pcb_data->current_frame ;
	else
		frames = BLOCK_LEN ;

	pcb_data->current_frame += frames ;

	return frames ;
} /* test_callback_func */

static void
callback_test (int converter, int channel_count, double target_snr)
{	TEST_CB_DATA test_callback_data ;
	SRC_STATE	*src_state = NULL ;

	double	freq, snr, src_ratio ;
	int		ch, error, frames, read_total, read_count ;

	printf ("\t%-22s (%2d channel%c) ............ ", "callback_test", channel_count, channel_count > 1 ? 's' : ' ') ;
	fflush (stdout) ;

	assert (channel_count <= MAX_CHANNELS) ;

	memset (input_serial, 0, sizeof (input_serial)) ;
	memset (input_interleaved, 0, sizeof (input_interleaved)) ;
	memset (output_interleaved, 0, sizeof (output_interleaved)) ;
	memset (output_serial, 0, sizeof (output_serial)) ;
	memset (&test_callback_data, 0, sizeof (test_callback_data)) ;

	frames = BUFFER_LEN ;

	/* Calculate channel_count separate windowed sine waves. */
	for (ch = 0 ; ch < channel_count ; ch++)
	{	freq = (200.0 + 33.333333333 * ch) / 44100.0 ;
		gen_windowed_sines (1, &freq, 1.0, input_serial + ch * frames, frames) ;
		} ;

	/* Interleave the data in preparation for SRC. */
	interleave_data (input_serial, input_interleaved, frames, channel_count) ;

	/* Perform sample rate conversion. */
	src_ratio = 0.95 ;
	test_callback_data.channels = channel_count ;
	test_callback_data.total_frames = frames ;
	test_callback_data.current_frame = 0 ;
	test_callback_data.data = input_interleaved ;

	if ((src_state = src_callback_new (test_callback_func, converter, channel_count, &error, &test_callback_data)) == NULL)
	{	printf ("\n\nLine %d : %s\n\n", __LINE__, src_strerror (error)) ;
		exit (1) ;
		} ;

	read_total = 0 ;
	while (read_total < frames)
	{	read_count = src_callback_read (src_state, src_ratio, frames - read_total, output_interleaved + read_total * channel_count) ;

		if (read_count <= 0)
			break ;

		read_total += read_count ;
		} ;

	if ((error = src_error (src_state)) != 0)
	{	printf ("\n\nLine %d : %s\n\n", __LINE__, src_strerror (error)) ;
		exit (1) ;
		} ;

	src_state = src_delete (src_state) ;

	if (fabs (read_total - src_ratio * frames) > 2)
	{	printf ("\n\nLine %d : bad output data length %d should be %d.\n", __LINE__,
					read_total, (int) floor (src_ratio * frames)) ;
		printf ("\tsrc_ratio  : %.4f\n", src_ratio) ;
		printf ("\tinput_len  : %d\n", frames) ;
		printf ("\toutput_len : %d\n\n", read_total) ;
		exit (1) ;
		} ;

	/* De-interleave data so SNR can be calculated for each channel. */
	deinterleave_data (output_interleaved, output_serial, frames, channel_count) ;

	for (ch = 0 ; ch < channel_count ; ch++)
	{	snr = calculate_snr (output_serial + ch * frames, frames, 1) ;
		if (snr < target_snr)
		{	printf ("\n\nLine %d: channel %d snr %f should be %f\n", __LINE__, ch, snr, target_snr) ;
			save_oct_float ("output.dat", input_serial, channel_count * frames, output_serial, channel_count * frames) ;
			exit (1) ;
			} ;
		} ;

	puts ("ok") ;

	return ;
} /* callback_test */

#if (defined(ENABLE_SINC_FAST_CONVERTER) || defined(ENABLE_SINC_MEDIUM_CONVERTER) || defined(ENABLE_SINC_BEST_CONVERTER))
static void
sinc_channel_parity_test (int converter)
{	static const double ratios [] = { 44100.0 / 48000.0, 48000.0 / 44100.0, 0.5, 2.0, 1.0 } ;
	static const int chan_list [] = { 2, 3, 4, 5, 6, 7, 8, 9, 10 } ;
	const int frames = 512 ;
	const int out_cap = 2048 ;
	float mono_in [512], mono_out [2048] ;
	float mc_in [512 * 10], mc_out [2048 * 10] ;
	double freq = 0.037 ;

	printf ("\t%-22s (%-24s) ... ", "channel_parity", src_get_name (converter)) ;
	fflush (stdout) ;

	gen_windowed_sines (1, &freq, 0.9, mono_in, frames) ;

	for (int r = 0 ; r < ARRAY_LEN (ratios) ; r++)
	{	SRC_DATA mono_data ;
		memset (&mono_data, 0, sizeof (mono_data)) ;
		mono_data.data_in = mono_in ;
		mono_data.input_frames = frames ;
		mono_data.data_out = mono_out ;
		mono_data.output_frames = out_cap ;
		mono_data.src_ratio = ratios [r] ;

		int error = src_simple (&mono_data, converter, 1) ;
		if (error != 0)
		{	printf ("\n\nLine %d : mono src_simple failed : %s\n\n", __LINE__, src_strerror (error)) ;
			exit (1) ;
			} ;

		for (int ci = 0 ; ci < ARRAY_LEN (chan_list) ; ci++)
		{	int ch_cnt = chan_list [ci] ;
			for (int i = 0 ; i < frames ; i++)
				for (int c = 0 ; c < ch_cnt ; c++)
					mc_in [i * ch_cnt + c] = (c & 1) ? -mono_in [i] : mono_in [i] ;

			SRC_DATA mc_data ;
			memset (&mc_data, 0, sizeof (mc_data)) ;
			mc_data.data_in = mc_in ;
			mc_data.input_frames = frames ;
			mc_data.data_out = mc_out ;
			mc_data.output_frames = out_cap ;
			mc_data.src_ratio = ratios [r] ;

			error = src_simple (&mc_data, converter, ch_cnt) ;
			if (error != 0)
			{	printf ("\n\nLine %d : %d-ch src_simple failed : %s\n\n", __LINE__, ch_cnt, src_strerror (error)) ;
				exit (1) ;
				} ;

			long n_cmp = MIN (mono_data.output_frames_gen, mc_data.output_frames_gen) ;
			if (labs (mono_data.output_frames_gen - mc_data.output_frames_gen) > 1 || n_cmp < 64)
			{	printf ("\n\nLine %d : frame count mismatch for %d ch at ratio %g (%ld vs %ld)\n\n",
					__LINE__, ch_cnt, ratios [r], mc_data.output_frames_gen, mono_data.output_frames_gen) ;
				exit (1) ;
				} ;

			for (long i = 0 ; i < n_cmp ; i++)
			{	for (int c = 0 ; c < ch_cnt ; c++)
				{	float expected = (c & 1) ? -mono_out [i] : mono_out [i] ;
					float got = mc_out [i * ch_cnt + c] ;
					if (fabsf (got - expected) > 1e-6f)
					{	printf ("\n\nLine %d : mismatch conv=%d ch=%d/%d ratio=%g frame=%ld got=%.9g expected=%.9g\n\n",
							__LINE__, converter, c, ch_cnt, ratios [r], i, (double) got, (double) expected) ;
						exit (1) ;
						} ;
					} ;
				} ;
			} ;
		} ;

	/* Verify in-call ratio ramping (src_ratio != last_ratio) across mono and 8-ch paths. */
	{	int error = 0 ;
		SRC_STATE *st_mono = src_new (converter, 1, &error) ;
		SRC_STATE *st_oct = src_new (converter, 8, &error) ;
		if (st_mono == NULL || st_oct == NULL)
		{	printf ("\n\nLine %d : src_new failed : %s\n\n", __LINE__, src_strerror (error)) ;
			exit (1) ;
			} ;
		for (int i = 0 ; i < frames ; i++)
			for (int c = 0 ; c < 8 ; c++)
				mc_in [i * 8 + c] = (c & 1) ? -mono_in [i] : mono_in [i] ;

		SRC_DATA dm, do8 ;
		memset (&dm, 0, sizeof (dm)) ;
		memset (&do8, 0, sizeof (do8)) ;
		dm.data_in = mono_in ;		dm.input_frames = frames ;	dm.data_out = mono_out ;	dm.output_frames = 64 ;		dm.src_ratio = 0.5 ;
		do8.data_in = mc_in ;		do8.input_frames = frames ;	do8.data_out = mc_out ;		do8.output_frames = 64 ;	do8.src_ratio = 0.5 ;
		if ((error = src_process (st_mono, &dm)) != 0 || (error = src_process (st_oct, &do8)) != 0)
		{	printf ("\n\nLine %d : varispeed prime failed : %s\n\n", __LINE__, src_strerror (error)) ;
			exit (1) ;
			} ;

		dm.data_in = mono_in ;		dm.input_frames = frames ;	dm.data_out = mono_out ;	dm.output_frames = 1500 ;	dm.src_ratio = 2.0 ;	dm.end_of_input = 1 ;
		do8.data_in = mc_in ;		do8.input_frames = frames ;	do8.data_out = mc_out ;		do8.output_frames = 1500 ;	do8.src_ratio = 2.0 ;	do8.end_of_input = 1 ;
		if ((error = src_process (st_mono, &dm)) != 0 || (error = src_process (st_oct, &do8)) != 0)
		{	printf ("\n\nLine %d : varispeed ramp failed : %s\n\n", __LINE__, src_strerror (error)) ;
			exit (1) ;
			} ;
		/* At fixed 0.5 ratio, remaining ~896 input frames yield ~448 output frames; ramping 0.5->2.0 yields >650. */
		if (dm.output_frames_gen < 650 || do8.output_frames_gen < 650 || labs (dm.output_frames_gen - do8.output_frames_gen) > 4)
		{	printf ("\n\nLine %d : varispeed ramp frame count bad (%ld vs %ld)\n\n",
				__LINE__, dm.output_frames_gen, do8.output_frames_gen) ;
			exit (1) ;
			} ;
		long n_ramp = MIN (dm.output_frames_gen, do8.output_frames_gen) ;
		for (long i = 0 ; i < n_ramp ; i++)
			for (int c = 0 ; c < 8 ; c++)
			{	float expected = (c & 1) ? -mono_out [i] : mono_out [i] ;
				float got = mc_out [i * 8 + c] ;
				if (fabsf (got - expected) > 1e-6f)
				{	printf ("\n\nLine %d : ramp mismatch ch=%d frame=%ld got=%.9g expected=%.9g\n\n",
						__LINE__, c, i, (double) got, (double) expected) ;
					exit (1) ;
					} ;
				} ;
		src_delete (st_mono) ;
		src_delete (st_oct) ;
		} ;

	/* Verify exact tail-tap boundary (filter_index == max_r) on unit impulse. */
	if (converter == SRC_SINC_FASTEST)
	{	float imp_in [64], imp_out [4096] ;
		memset (imp_in, 0, sizeof (imp_in)) ;
		imp_in [0] = 1.0f ;
		SRC_DATA imp_data ;
		memset (&imp_data, 0, sizeof (imp_data)) ;
		imp_data.data_in = imp_in ;
		imp_data.input_frames = 64 ;
		imp_data.data_out = imp_out ;
		imp_data.output_frames = 4096 ;
		imp_data.src_ratio = 64.0 ;
		int error = src_simple (&imp_data, converter, 1) ;
		if (error != 0 || fabsf (imp_out [1231]) < 1e-7f || imp_out [1232] != 0.0f)
		{	printf ("\n\nLine %d : tail-tap boundary failed (err=%d out[1231]=%.9g out[1232]=%.9g)\n\n",
				__LINE__, error, (double) imp_out [1231], (double) imp_out [1232]) ;
			exit (1) ;
			} ;
		} ;

	puts ("ok") ;
} /* sinc_channel_parity_test */
#endif

