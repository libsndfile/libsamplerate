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

#include <samplerate.h>

#include "util.h"

static void name_test (void) ;
static void error_test (void) ;
static void src_ratio_test (void) ;
static void zero_input_test (int converter) ;
static void get_channels_test (int converter);
static void channel_consistency_test (int converter) ;

int
main (void)
{
	puts ("") ;

	printf ("    version : %s\n\n", src_get_version ()) ;

	/* Current max converter is SRC_LINEAR. */
	name_test () ;

	error_test () ;

	src_ratio_test () ;

	zero_input_test (SRC_ZERO_ORDER_HOLD) ;
	zero_input_test (SRC_LINEAR) ;
#ifdef ENABLE_SINC_FAST_CONVERTER
	zero_input_test (SRC_SINC_FASTEST) ;
#endif
	get_channels_test (SRC_ZERO_ORDER_HOLD) ;
	get_channels_test (SRC_LINEAR) ;
#ifdef ENABLE_SINC_FAST_CONVERTER
	get_channels_test (SRC_SINC_FASTEST) ;
#endif
	channel_consistency_test (SRC_ZERO_ORDER_HOLD) ;
	channel_consistency_test (SRC_LINEAR) ;
	puts ("") ;
	return 0 ;
} /* main */

static void
name_test (void)
{	const char	*name ;
	int	k = 0 ;

	puts ("    name_test :") ;

	while (1)
	{	name = src_get_name (k) ;
		if (name == NULL)
			break ;
		printf ("\tName %d : %s\n", k, name) ;
		printf ("\tDesc %d : %s\n", k, src_get_description (k)) ;
		k ++ ;
		} ;

	puts ("") ;

	return ;
} /* name_test */

/*------------------------------------------------------------------------------
*/

typedef struct
{	double	ratio ;
	int		should_pass ;
} RATIO_TEST ;

static RATIO_TEST ratio_test [] =
{	{	1.0 / 256.1,	0 },
	{	1.0 / 256.0,	1 },
	{	1.0,			1 },
	{	256.0, 			1 },
	{	256.1,			0 },
	{	-1.0,			0 }
} ;

static void
src_ratio_test (void)
{	int k ;

	puts ("    src_ratio_test (SRC ratio must be in range [1/256, 256]):" ) ;


	for (k = 0 ; k < ARRAY_LEN (ratio_test) ; k++)
	{	if (ratio_test [k].should_pass && src_is_valid_ratio (ratio_test [k].ratio) == 0)
		{	printf ("\n\nLine %d : SRC ratio %f should have passed.\n\n", __LINE__, ratio_test [k].ratio) ;
			exit (1) ;
			} ;
		if (! ratio_test [k].should_pass && src_is_valid_ratio (ratio_test [k].ratio) != 0)
		{	printf ("\n\nLine %d : SRC ratio %f should not have passed.\n\n", __LINE__, ratio_test [k].ratio) ;
			exit (1) ;
			} ;
		printf ("\t SRC ratio (%9.5f) : %s ................... ok\n", ratio_test [k].ratio,
			(ratio_test [k].should_pass ? "pass" : "fail")) ;
		} ;

	puts ("") ;

	return ;
} /* src_ratio_test */

static void
error_test (void)
{	const char *errorstr ;
	int		k, errors = 0 ;

	puts ("    error_test :") ;

	for (k = 0 ; 1 ; k++)
	{	errorstr = src_strerror (k) ;
		printf ("\t%-2d : %s\n", k, errorstr) ;
		if (errorstr == NULL)
		{	errors ++ ;
			continue ;
			} ;
		if (strstr (errorstr, "Placeholder.") == errorstr)
			break ;
		} ;

	if (errors != 0)
	{	printf ("\n\nLine %d : Missing error numbers above.\n\n", __LINE__) ;
		exit (1) ;
		} ;

	puts ("") ;

	return ;
} /* error_test */

static void
zero_input_test (int converter)
{	SRC_DATA data ;
	SRC_STATE *state ;
	float out [100] ;
	int error ;

	printf ("    %s (%-26s) ........ ", __func__, src_get_name (converter)) ;
	fflush (stdout) ;

	if ((state = src_new (converter, 1, &error)) == NULL)
	{	printf ("\n\nLine %d : src_new failed : %s.\n\n", __LINE__, src_strerror (error)) ;
		exit (1) ;
		} ;

	data.data_in = (float *) (size_t) 0xdeadbeef ;
	data.input_frames = 0 ;
	data.data_out = out ;
	data.output_frames = ARRAY_LEN (out) ;
	data.end_of_input = 0 ;
	data.src_ratio = 1.0 ;

	if ((error = src_process (state, &data)))
	{	printf ("\n\nLine %d : src_new failed : %s.\n\n", __LINE__, src_strerror (error)) ;
		exit (1) ;
		} ;

	state = src_delete (state) ;

	puts ("ok") ;
} /* zero_input_test */

static void get_channels_test(int converter)
{
	SRC_STATE *state;
	int channels_in, channels_out;
	const char *errorstr;

	state = NULL;
	if ((channels_out = src_get_channels(state)) >= 0)
	{
		printf ("\n\nLine %d : Return value should be negative, was : %d.\n\n", __LINE__, channels_out) ;
		exit (1) ;
	}
	errorstr = src_strerror(-channels_out);
	if (!strstr(errorstr, "NULL"))
	{
		printf ("\n\nLine %d : Inverted output should be valid error code mentioning a NULL pointer, was : %s.\n\n", __LINE__, errorstr) ;
		exit (1) ;
	}

	for (channels_in = 1; channels_in <= 8; channels_in++)
	{
		int error;
		state = src_new(converter, channels_in, &error);
		if ((channels_out = src_get_channels(state)) != channels_in)
		{
			printf ("\n\nLine %d : Return value should be %d, was : %d.\n\n", __LINE__, channels_in, channels_out) ;
			exit (1) ;
		}
		state = src_delete(state);
	}
}

#define CC_MAX_CHANNELS	9
#define CC_IN_FRAMES	64
#define CC_OUT_FRAMES	512

static void
channel_consistency_test (int converter)
{	static const double ratios [] = { 0.099, 0.3, 1.1, 3.1, 9.9 } ;
	static float mono_in [CC_IN_FRAMES], mono_out [CC_OUT_FRAMES] ;
	static float multi_in [CC_IN_FRAMES * CC_MAX_CHANNELS], multi_out [CC_OUT_FRAMES * CC_MAX_CHANNELS] ;
	SRC_STATE *mono_state, *multi_state ;
	SRC_DATA mono_data, multi_data ;
	int r, channels, in_frames, block, k, ch ;
	long i ;

	printf ("    %s (%-26s) ", __func__, src_get_name (converter)) ;
	fflush (stdout) ;

	/*
	** The same signal in every channel must give the same frame counts,
	** and the mono output in every channel, whatever the channel count.
	** Single frame inputs are left out: the linear converter reads before
	** the start of the input in that case, which is a separate bug (#208).
	*/
	for (r = 0 ; r < ARRAY_LEN (ratios) ; r++)
		for (channels = 2 ; channels <= CC_MAX_CHANNELS ; channels++)
			for (in_frames = 2 ; in_frames <= CC_IN_FRAMES ; in_frames++)
			{	mono_state = src_new (converter, 1, NULL) ;
				multi_state = src_new (converter, channels, NULL) ;
				if (mono_state == NULL || multi_state == NULL)
				{	printf ("\n\nLine %d : src_new failed.\n\n", __LINE__) ;
					exit (1) ;
					} ;

				for (block = 0 ; block < 4 ; block++)
				{	for (k = 0 ; k < in_frames ; k++)
					{	mono_in [k] = (float) (((block * 37 + k * 11) % 23) - 11) / 16.0f ;
						for (ch = 0 ; ch < channels ; ch++)
							multi_in [k * channels + ch] = mono_in [k] ;
						} ;

					memset (&mono_data, 0, sizeof (mono_data)) ;
					mono_data.data_in = mono_in ;
					mono_data.input_frames = in_frames ;
					mono_data.data_out = mono_out ;
					mono_data.output_frames = CC_OUT_FRAMES ;
					mono_data.src_ratio = ratios [r] ;

					multi_data = mono_data ;
					multi_data.data_in = multi_in ;
					multi_data.data_out = multi_out ;

					src_process (mono_state, &mono_data) ;
					src_process (multi_state, &multi_data) ;

					if (mono_data.input_frames_used != multi_data.input_frames_used
							|| mono_data.output_frames_gen != multi_data.output_frames_gen)
					{	printf ("\n\nLine %d : ratio %g, %d channels, %d input frames, block %d : used/generated %ld/%ld, but %ld/%ld for 1 channel.\n\n",
								__LINE__, ratios [r], channels, in_frames, block,
								multi_data.input_frames_used, multi_data.output_frames_gen,
								mono_data.input_frames_used, mono_data.output_frames_gen) ;
						exit (1) ;
						} ;

					for (i = 0 ; i < mono_data.output_frames_gen ; i++)
						for (ch = 0 ; ch < channels ; ch++)
							if (multi_out [i * channels + ch] != mono_out [i])
							{	printf ("\n\nLine %d : ratio %g, %d channels : output differs from mono at frame %ld (%d input frames, block %d, %.9g vs %.9g).\n\n",
										__LINE__, ratios [r], channels, i, in_frames, block, multi_out [i * channels + ch], mono_out [i]) ;
								exit (1) ;
								} ;
					} ;

				src_delete (mono_state) ;
				src_delete (multi_state) ;
				} ;

	puts ("ok") ;
} /* channel_consistency_test */
