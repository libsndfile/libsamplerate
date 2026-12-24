/*
** Copyright (c) 2008-2016, Erik de Castro Lopo <erikd@mega-nerd.com>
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
#include <math.h>
#include <samplerate.h>

#include "util.h"

static void
downsample_test (int converter)
{	static float in [1000], out [10] ;
	SRC_DATA data ;

    printf ("        downsample_test     (%-28s) ....... ", src_get_name (converter)) ;
	fflush (stdout) ;

	data.src_ratio = 1.0 / 255.0 ;
	data.input_frames = ARRAY_LEN (in) ;
	data.output_frames = ARRAY_LEN (out) ;
	data.data_in = in ;
	data.data_out = out ;

	if (src_simple (&data, converter, 1))
	{	puts ("src_simple failed.") ;
		exit (1) ;
		} ;

	puts ("ok") ;
} /* downsample_test */

#if (defined(ENABLE_SINC_FAST_CONVERTER) || defined(ENABLE_SINC_MEDIUM_CONVERTER) || defined(ENABLE_SINC_BEST_CONVERTER))
static void
multichan_min_ratio_test (int converter)
{	static const int chan_counts [] = { 1, 2, 3, 4, 6, 8 } ;
	int c, i, ch ;
	const int in_frames = (converter == SRC_SINC_BEST_QUALITY) ? 80000 : 30000 ;
	const int out_frames = 512 ;

	printf ("        multichan_min_ratio (%-28s) ....... ", src_get_name (converter)) ;
	fflush (stdout) ;

	for (c = 0 ; c < ARRAY_LEN (chan_counts) ; c++)
	{	int channels = chan_counts [c] ;
		float *in = (float *) calloc ((size_t) in_frames * channels, sizeof (float)) ;
		float *out = (float *) calloc ((size_t) out_frames * channels, sizeof (float)) ;
		SRC_DATA data ;
		int error ;

		if (!in || !out)
		{	puts ("calloc failed.") ;
			exit (1) ;
			} ;

		for (i = 0 ; i < in_frames ; i++)
		{	float v = (float) sin (2.0 * 3.14159265358979323846 * 0.0005 * i) ;
			for (ch = 0 ; ch < channels ; ch++)
				in [i * channels + ch] = v ;
			} ;

		data.data_in = in ;
		data.data_out = out ;
		data.input_frames = in_frames ;
		data.output_frames = out_frames ;
		data.end_of_input = 1 ;
		data.src_ratio = 1.0 / 256.0 ;

		if ((error = src_simple (&data, converter, channels)) != 0)
		{	printf ("\n\nLine %d : channels=%d failed: %s\n\n", __LINE__, channels, src_strerror (error)) ;
			exit (1) ;
			} ;

		if (data.input_frames_used != in_frames || data.output_frames_gen <= 0)
		{	printf ("\n\nLine %d : channels=%d ratio=1/256 stalled: used=%ld/%d gen=%ld\n\n",
					__LINE__, channels, data.input_frames_used, in_frames, data.output_frames_gen) ;
			exit (1) ;
			} ;

		for (i = 0 ; i < data.output_frames_gen ; i++)
			for (ch = 1 ; ch < channels ; ch++)
				if (out [i * channels + ch] != out [i * channels])
				{	printf ("\n\nLine %d : channel %d mismatch at frame %d\n\n", __LINE__, ch, i) ;
					exit (1) ;
					} ;

		free (in) ;
		free (out) ;
		} ;

	puts ("ok") ;
} /* multichan_min_ratio_test */
#endif

int
main (void)
{
	puts ("") ;

	downsample_test (SRC_ZERO_ORDER_HOLD) ;
	downsample_test (SRC_LINEAR) ;
#ifdef ENABLE_SINC_FAST_CONVERTER
	downsample_test (SRC_SINC_FASTEST) ;
	multichan_min_ratio_test (SRC_SINC_FASTEST) ;
#endif
#ifdef ENABLE_SINC_MEDIUM_CONVERTER
	downsample_test (SRC_SINC_MEDIUM_QUALITY) ;
	multichan_min_ratio_test (SRC_SINC_MEDIUM_QUALITY) ;
#endif
#ifdef ENABLE_SINC_BEST_CONVERTER
	downsample_test (SRC_SINC_BEST_QUALITY) ;
	multichan_min_ratio_test (SRC_SINC_BEST_QUALITY) ;
#endif

	puts ("") ;

	return 0 ;
} /* main */
