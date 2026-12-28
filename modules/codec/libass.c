/*****************************************************************************
 * SSA/ASS subtitle decoder using libass.
 *****************************************************************************
 * Copyright (C) 2008-2009 VLC authors and VideoLAN
 *
 * Authors: Laurent Aimar <fenrir@videolan.org>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston MA 02110-1301, USA.
 *****************************************************************************/

/*****************************************************************************
 * Preamble
 *****************************************************************************/

#ifdef HAVE_CONFIG_H
#   include "config.h"
#endif

#include <stdarg.h>
#include <string.h>
#include <limits.h>
#include <assert.h>
#include <math.h>

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_codec.h>
#include <vlc_input.h>
#include <vlc_dialog.h>
#include <vlc_stream.h>
#include <vlc_messages.h>

#include <ass/ass.h>

#if LIBASS_VERSION < 0x01300000
# define ASS_FONTPROVIDER_AUTODETECT 1
#endif

#if defined(_WIN32)
#   include <vlc_charset.h>
#endif

/*****************************************************************************
 * Module descriptor
 *****************************************************************************/
static int  Create ( vlc_object_t * );
static void Destroy( vlc_object_t * );

#define TEXT_SSA_FONTSDIR   N_("Additional fonts directory")

#ifdef HAVE_ASS_COMPOSITOR
#define TEXT_SSA_COMPOSITOR N_("Let libass blend subtitles")
#define LONGTEXT_SSA_COMPOSITOR N_("Subtitles are blended by libass, and only " \
    "parts which have changed are converted again. This is faster, and needed for " \
    "emoji with colors. \"Automatic\" only uses it for HDR subtitles, subtitles with " \
    "\"Color Match: Generic\", and SDR subtitles with a declared color space on HDR video.")

static const int pi_compositor_values[] = { -1, 0, 1 };
static const char *const ppsz_compositor_texts[] = { N_("Automatic"), N_("Disable"), N_("Enable") };

#define TEXT_SSA_COLOR_GLYPHS N_("Use colors of fonts")
#define LONGTEXT_SSA_COLOR_GLYPHS N_("Show emoji with the colors of their font. " \
    "This requires that libass blends subtitles.")
#endif

vlc_module_begin ()
    set_shortname( N_("Subtitles (advanced)"))
    set_description( N_("Subtitle renderers using libass") )
    set_capability( "spu decoder", 100 )
    set_subcategory( SUBCAT_INPUT_SCODEC )
    set_callbacks( Create, Destroy )
    add_string("ssa-fontsdir", NULL, TEXT_SSA_FONTSDIR, NULL)
#ifdef HAVE_ASS_COMPOSITOR
    add_integer("ssa-compositor", 1, TEXT_SSA_COMPOSITOR, LONGTEXT_SSA_COMPOSITOR)
        change_integer_list( pi_compositor_values, ppsz_compositor_texts )
    add_bool("ssa-color-glyphs", true, TEXT_SSA_COLOR_GLYPHS, LONGTEXT_SSA_COLOR_GLYPHS)
#endif
vlc_module_end ()

/*****************************************************************************
 * Local prototypes
 *****************************************************************************/
static int DecodeBlock( decoder_t *, block_t * );
static void Flush( decoder_t * );

/* */
typedef struct
{
    vlc_tick_t     i_last_pts;
    vlc_tick_t     i_max_stop;

    /* The following fields of decoder_sys_t are shared between decoder and spu units */
    vlc_mutex_t    lock;
    int            i_refcount;

    /* */
    ASS_Library    *p_library;
    ASS_Renderer   *p_renderer;

    /* */
    ASS_Track      *p_track;

#ifdef HAVE_ASS_COMPOSITOR
    ASS_Compositor *p_compositor; /* NULL if disabled */
    /* Pictures of the last frame, to reuse them if a region didn't change */
    struct region_picture
    {
        uint64_t   id;
        picture_t *p_picture;
    }              *p_pictures;
    size_t         i_pictures;
    /* Last compositor render state, preserved across subpicture_t instances */
    const subpicture_t *p_last_subpic;
    unsigned       i_last_width;
    unsigned       i_last_height;
    unsigned       i_last_sar_num;
    unsigned       i_last_sar_den;
    bool           b_last_hdr;
    bool           b_lazy_compositor;
    bool           b_color_glyphs;
#endif
} decoder_sys_t;
static void DecSysRelease( decoder_sys_t *p_sys );
static void DecSysHold( decoder_sys_t *p_sys );

/* */
static void SubpictureUpdate( subpicture_t *, const struct vlc_spu_updater_configuration * );
static void SubpictureDestroy( subpicture_t * );

typedef struct
{
    decoder_sys_t *p_dec_sys;
    vlc_tick_t    i_pts;
} libass_spu_updater_sys_t;

typedef struct
{
    int x0;
    int y0;
    int x1;
    int y1;
} rectangle_t;

static int BuildRegions( rectangle_t *p_region, int i_max_region, ASS_Image *p_img_list, int i_width, int i_height );
static void RegionDraw( subpicture_region_t *p_region, ASS_Image *p_img );
#ifdef HAVE_ASS_COMPOSITOR
static void CompositorUpdate( decoder_sys_t *, subpicture_t *, const video_format_t *p_fmt_dst,
                              bool b_fmt_changed, vlc_tick_t i_date );
static void CompositorClearPictures( decoder_sys_t * );
static void ConvertColor( float rgb[3], ASS_ColorSource, ASS_RegionRole, void *p_track );
static void ConvertGenericColor( float rgb[3], ASS_ColorSource, ASS_RegionRole, void *p_track );
#endif
static void OldEngineClunkyRollInfoPatch( decoder_t *p_dec, ASS_Track * );

//#define DEBUG_REGION

static void vlc_ass_msg_handler(int level, const char *fmt, va_list va, void *data) {
    decoder_t *p_dec = data;
    msg_GenericVa( p_dec, VLC_MSG_DBG, fmt, va );
}

static bool IsFontAttachment( const input_attachment_t *p_attach )
{
    /* Font media types from RFC 9559 (Matroska), section 21.2 */
    static const char *const font_mimetypes[] = {
        "font/sfnt",
        "font/ttf",
        "font/otf",
        "font/collection",
        "font/woff",
        "font/woff2",
        /* legacy media types */
        "application/x-truetype-font",
        "application/x-font-ttf",
        "application/vnd.ms-opentype",
        "application/font-sfnt",
        "application/font-woff",
        /* written by MKVToolNix, not (yet) listed in RFC 9559 */
        "application/x-font-otf",
    };
    static const char *const font_exts[] = { ".ttf", ".otf", ".ttc" };

    for( size_t i = 0; i < ARRAY_SIZE(font_mimetypes); i++ )
        if( !strcasecmp( p_attach->psz_mime, font_mimetypes[i] ) )
            return true;

    /* Fallback on the extension, for files muxed with a wrong MIME type */
    size_t i_len = strlen( p_attach->psz_name );
    if( i_len > 4 )
    {
        const char *ext = p_attach->psz_name + i_len - 4;
        for( size_t i = 0; i < ARRAY_SIZE(font_exts); i++ )
            if( !strcasecmp( ext, font_exts[i] ) )
                return true;
    }
    return false;
}

#ifdef HAVE_ASS_COMPOSITOR
static bool HasDeclaredSdrColorSpace( const ASS_Track *p_track )
{
    return p_track->TransferFunction == ASS_TRANSFER_LINEAR ||
           p_track->ColorPrimaries == ASS_PRIMARIES_BT2020 ||
           p_track->ColorPrimaries == ASS_PRIMARIES_DISPLAY_P3 ||
           p_track->ColorPrimaries == ASS_PRIMARIES_BT601_525 ||
           p_track->ColorPrimaries == ASS_PRIMARIES_BT601_625;
}
#endif

/*****************************************************************************
 * Create: Open libass decoder.
 *****************************************************************************/
static int Create( vlc_object_t *p_this )
{
    decoder_t *p_dec = (decoder_t *)p_this;
    decoder_sys_t *p_sys;

    if( p_dec->fmt_in->i_codec != VLC_CODEC_SSA )
        return VLC_EGENERIC;

    p_dec->pf_decode = DecodeBlock;
    p_dec->pf_flush  = Flush;

    p_dec->p_sys = p_sys = malloc( sizeof( decoder_sys_t ) );
    if( !p_sys )
        return VLC_ENOMEM;

    /* */
    vlc_mutex_init( &p_sys->lock );
    p_sys->i_refcount = 1;
    p_sys->i_last_pts = VLC_TICK_INVALID;
    p_sys->i_max_stop = VLC_TICK_INVALID;
    p_sys->p_library  = NULL;
    p_sys->p_renderer = NULL;
    p_sys->p_track    = NULL;
#ifdef HAVE_ASS_COMPOSITOR
    p_sys->p_compositor   = NULL;
    p_sys->p_pictures     = NULL;
    p_sys->i_pictures     = 0;
    p_sys->p_last_subpic  = NULL;
    p_sys->i_last_width   = 0;
    p_sys->i_last_height  = 0;
    p_sys->i_last_sar_num = 0;
    p_sys->i_last_sar_den = 0;
    p_sys->b_last_hdr     = false;
    p_sys->b_lazy_compositor = false;
    p_sys->b_color_glyphs = false;
#endif

    /* Create libass library */
    ASS_Library *p_library = p_sys->p_library = ass_library_init();
    if( !p_library )
    {
        msg_Warn( p_dec, "Libass library creation failed" );
        DecSysRelease( p_sys );
        return VLC_EGENERIC;
    }

    ass_set_message_cb(p_library, vlc_ass_msg_handler, p_dec);

    /* load attachments */
    input_attachment_t  **pp_attachments;
    int                   i_attachments;
    if( decoder_GetInputAttachments( p_dec, &pp_attachments, &i_attachments ))
    {
        i_attachments = 0;
        pp_attachments = NULL;
    }
    for( int k = 0; k < i_attachments; k++ )
    {
        input_attachment_t *p_attach = pp_attachments[k];

        if( IsFontAttachment( p_attach ) )
        {
            msg_Dbg( p_dec, "adding embedded font %s", p_attach->psz_name );

            ass_add_font( p_sys->p_library, p_attach->psz_name, p_attach->p_data, p_attach->i_data );
        }
        vlc_input_attachment_Release( p_attach );
    }
    free( pp_attachments );

    char *psz_fontsdir = var_InheritString( p_dec, "ssa-fontsdir" );
    if( psz_fontsdir )
    {
        ass_set_fonts_dir( p_library, psz_fontsdir );
        free( psz_fontsdir );
    }

    ass_set_extract_fonts( p_library, true );
    ass_set_style_overrides( p_library, NULL );

    /* Create the renderer */
    ASS_Renderer *p_renderer = p_sys->p_renderer = ass_renderer_init( p_library );
    if( !p_renderer )
    {
        msg_Warn( p_dec, "Libass renderer creation failed" );
        DecSysRelease( p_sys );
        return VLC_EGENERIC;
    }

    ass_set_use_margins( p_renderer, false);
    //if( false )
    //    ass_set_margins( p_renderer, int t, int b, int l, int r);
    ass_set_font_scale( p_renderer, 1.0 );
    ass_set_line_spacing( p_renderer, 0.0 );

#if defined( __ANDROID__ )
    const char *psz_font, *psz_family;
    const char *psz_font_droid = "/system/fonts/DroidSans-Bold.ttf";
    const char *psz_family_droid = "Droid Sans Bold";
    const char *psz_font_noto = "/system/fonts/NotoSansCJK-Regular.ttc";
    const char *psz_family_noto = "Noto Sans";

    // Workaround for Android 5.0+, since libass doesn't parse the XML yet
    if( access( psz_font_noto, R_OK ) != -1 )
    {
        psz_font = psz_font_noto;
        psz_family = psz_family_noto;
    }
    else
    {
        psz_font = psz_font_droid;
        psz_family = psz_family_droid;
    }

#elif defined( __APPLE__ )
    const char *psz_font = NULL; /* We don't ship a default font with VLC */
    const char *psz_family = "Helvetica Neue"; /* Use HN if we can't find anything more suitable - Arial is not on all Apple platforms */
#else
    const char *psz_font = NULL; /* We don't ship a default font with VLC */
    const char *psz_family = "Arial"; /* Use Arial if we can't find anything more suitable */
#endif

#ifdef HAVE_FONTCONFIG
#if defined(_WIN32)
    vlc_dialog_id *p_dialog_id =
        vlc_dialog_display_progress( p_dec, true, 0.0, NULL,
                                    _("Building font cache"),
                                    _( "Please wait while your font cache is rebuilt.\n"
                                    "This should take less than a minute." ) );
#endif
    ass_set_fonts( p_renderer, psz_font, psz_family, ASS_FONTPROVIDER_AUTODETECT, NULL, 1 );  // setup default font/family
#if defined(_WIN32)
    if( p_dialog_id != 0 )
        vlc_dialog_release( p_dec, p_dialog_id );
#endif
#else
    ass_set_fonts( p_renderer, psz_font, psz_family, ASS_FONTPROVIDER_AUTODETECT, NULL, 0 );
#endif

    /* Anything else than NONE will break smooth img updating.
       TODO: List and force ASS_HINTING_LIGHT for known problematic fonts */
    ass_set_hinting( p_renderer, ASS_HINTING_NONE );

    /* Add a track */
    ASS_Track *p_track = p_sys->p_track = ass_new_track( p_sys->p_library );
    if( !p_track )
    {
        DecSysRelease( p_sys );
        return VLC_EGENERIC;
    }
    ass_process_codec_private( p_track, p_dec->fmt_in->p_extra, p_dec->fmt_in->i_extra );
    OldEngineClunkyRollInfoPatch( p_dec, p_track );

#ifdef HAVE_ASS_COMPOSITOR
    const bool b_hdr = p_track->TransferFunction == ASS_TRANSFER_PQ ||
                       p_track->TransferFunction == ASS_TRANSFER_HLG;
    /* No output can display signs like the video, so convert them to SDR. This is only for
     * ass_render_frame(). */
    ass_set_hdr_to_sdr( p_renderer, true );

    /* Colors of other SDR scripts are supposed to match the video, whatever they declare */
    const bool b_generic = p_track->ColorMatch == ASS_COLOR_MATCH_GENERIC;

    /* Emoji presentation preservation (Spec §5.2) requires libass >= 0x01705006 */
    p_sys->b_color_glyphs = var_InheritBool( p_dec, "ssa-color-glyphs" ) &&
                            ass_library_version() >= 0x01705006;

    const int64_t i_compositor = var_InheritInteger( p_dec, "ssa-compositor" );
    if( i_compositor > 0 || ( i_compositor < 0 && ( b_hdr || b_generic ) ) )
    {
        p_sys->p_compositor = ass_compositor_new( p_renderer, ASS_PIXFMT_RGBA8 );
        if( !p_sys->p_compositor )
        {
            DecSysRelease( p_sys );
            return VLC_ENOMEM;
        }
        if( b_hdr )
            ass_compositor_set_color_func( p_sys->p_compositor, ConvertColor, p_track );
        else if( b_generic )
            ass_compositor_set_color_func( p_sys->p_compositor, ConvertGenericColor, p_track );
        ass_track_set_feature( p_track, ASS_FEATURE_COLOR_GLYPHS, p_sys->b_color_glyphs );
    }
    else if( i_compositor < 0 && HasDeclaredSdrColorSpace( p_track ) )
    {
        /* Spec §6.2 Row 3: defer compositor creation until an HDR target is seen,
         * so SDR-on-SDR playback stays on ass_render_frame(). */
        p_sys->b_lazy_compositor = true;
    }
#endif

    p_dec->fmt_out.i_codec = VLC_CODEC_RGBA;

    return VLC_SUCCESS;
}

/*****************************************************************************
 * Destroy: finish
 *****************************************************************************/
static void Destroy( vlc_object_t *p_this )
{
    decoder_t *p_dec = (decoder_t *)p_this;

    DecSysRelease( p_dec->p_sys );
}

static void DecSysHold( decoder_sys_t *p_sys )
{
    vlc_mutex_lock( &p_sys->lock );
    p_sys->i_refcount++;
    vlc_mutex_unlock( &p_sys->lock );
}
static void DecSysRelease( decoder_sys_t *p_sys )
{
    /* */
    vlc_mutex_lock( &p_sys->lock );
    p_sys->i_refcount--;
    if( p_sys->i_refcount > 0 )
    {
        vlc_mutex_unlock( &p_sys->lock );
        return;
    }
    vlc_mutex_unlock( &p_sys->lock );

#ifdef HAVE_ASS_COMPOSITOR
    CompositorClearPictures( p_sys );
    ass_compositor_free( p_sys->p_compositor );
#endif
    if( p_sys->p_track )
        ass_free_track( p_sys->p_track );
    if( p_sys->p_renderer )
        ass_renderer_done( p_sys->p_renderer );
    if( p_sys->p_library )
        ass_library_done( p_sys->p_library );

    free( p_sys );
}

/*****************************************************************************
 * Flush:
 *****************************************************************************/
static void Flush( decoder_t *p_dec )
{
    decoder_sys_t *p_sys = p_dec->p_sys;

    p_sys->i_max_stop = VLC_TICK_INVALID;
    p_sys->i_last_pts = VLC_TICK_INVALID;
}

/****************************************************************************
 * DecodeBlock:
 ****************************************************************************/
static int DecodeBlock( decoder_t *p_dec, block_t *p_block )
{
    decoder_sys_t *p_sys = p_dec->p_sys;

    subpicture_t *p_spu = NULL;

    if( p_block == NULL ) /* No Drain */
        return VLCDEC_SUCCESS;

    if( p_block->i_flags & BLOCK_FLAG_CORRUPTED )
    {
        Flush( p_dec );
        block_Release( p_block );
        return VLCDEC_SUCCESS;
    }

    if( p_block->i_buffer == 0 || p_block->p_buffer[0] == '\0' )
    {
        block_Release( p_block );
        return VLCDEC_SUCCESS;
    }

    if( p_block->i_pts != p_sys->i_last_pts )
    {
        libass_spu_updater_sys_t *p_spu_sys = malloc( sizeof(*p_spu_sys) );
        if( !p_spu_sys )
        {
            block_Release( p_block );
            return VLCDEC_SUCCESS;
        }

        static const struct vlc_spu_updater_ops spu_ops =
        {
            .update   = SubpictureUpdate,
            .destroy  = SubpictureDestroy,
        };

        subpicture_updater_t updater = {
            .sys = p_spu_sys,
            .ops = &spu_ops,
        };

        p_spu = decoder_NewSubpicture( p_dec, &updater );
        if( !p_spu )
        {
            msg_Warn( p_dec, "can't get spu buffer" );
            free( p_spu_sys );
            block_Release( p_block );
            return VLCDEC_SUCCESS;
        }

        p_spu_sys->p_dec_sys = p_sys;
        p_spu_sys->i_pts = p_block->i_pts;
        p_spu->i_start = p_block->i_pts;
        p_spu->i_stop = __MAX( p_sys->i_max_stop, p_block->i_pts + p_block->i_length );
        p_spu->b_ephemer = true;

        p_sys->i_max_stop = p_spu->i_stop;

        DecSysHold( p_sys ); /* Keep a reference for the returned subpicture */
    }

    p_sys->i_last_pts = p_block->i_pts;

    vlc_mutex_lock( &p_sys->lock );
    if( p_sys->p_track )
    {
        ass_process_chunk( p_sys->p_track,(void *) p_block->p_buffer, p_block->i_buffer,
                           MS_FROM_VLC_TICK( p_block->i_pts ), MS_FROM_VLC_TICK( p_block->i_length ) );
    }
    vlc_mutex_unlock( &p_sys->lock );

    block_Release( p_block );

    if( p_spu )
        decoder_QueueSub( p_dec, p_spu );

    return VLCDEC_SUCCESS;
}

#ifdef HAVE_ASS_COMPOSITOR
static bool IsHdrFormat( const video_format_t *p_fmt )
{
    /* Dolby Vision always is HDR, but profile 5 has no transfer function. */
    return p_fmt->transfer == TRANSFER_FUNC_SMPTE_ST2084 ||
           p_fmt->transfer == TRANSFER_FUNC_HLG ||
           p_fmt->dovi.version_major > 0;
}
#endif

static video_format_t RegionFormat( const video_format_t *p_fmt_dst, const ASS_Track *p_track )
{
    video_format_t fmt_region = *p_fmt_dst;
    fmt_region.i_chroma   = VLC_CODEC_RGBA;
    fmt_region.i_x_offset = 0;
    fmt_region.i_y_offset = 0;
    fmt_region.p_palette  = NULL;
    fmt_region.alpha_mode = ALPHA_MODE_STRAIGHT;
    fmt_region.transfer = TRANSFER_FUNC_SRGB;
    fmt_region.primaries = COLOR_PRIMARIES_SRGB;
    fmt_region.space = COLOR_SPACE_SRGB;
    fmt_region.color_range = COLOR_RANGE_FULL;

    /* The luminance of the video doesn't matter for subtitles. If it's set, this is the one
     * of white on HDR displays, for outputs supporting this. */
    memset( &fmt_region.mastering, 0, sizeof(fmt_region.mastering) );
    memset( &fmt_region.lighting, 0, sizeof(fmt_region.lighting) );
    memset( &fmt_region.dovi, 0, sizeof(fmt_region.dovi) );
#ifdef HAVE_ASS_COMPOSITOR
    if( p_track->ReferenceWhite > 0 && IsHdrFormat( p_fmt_dst ) )
        fmt_region.mastering.max_luminance = 10000 * VLC_CLIP( p_track->ReferenceWhite, 1, 10000 );
#else
    VLC_UNUSED( p_track );
#endif
    return fmt_region;
}

/****************************************************************************
 *
 ****************************************************************************/
static void SubpictureUpdate( subpicture_t *p_subpic,
                              const struct vlc_spu_updater_configuration *cfg )
{
    libass_spu_updater_sys_t *p_spusys = p_subpic->updater.sys;
    decoder_sys_t *p_sys = p_spusys->p_dec_sys;
    const video_format_t *p_fmt_src = cfg->current.video_src;
    const video_format_t *p_fmt_dst = cfg->current.video_dst;

    bool b_fmt_src = p_fmt_src->i_visible_width  != cfg->previous.video_src->i_visible_width ||
                     p_fmt_src->i_visible_height != cfg->previous.video_src->i_visible_height;
    bool b_fmt_dst = !video_format_IsSimilar(cfg->previous.video_dst, p_fmt_dst);

    vlc_mutex_lock( &p_sys->lock );

    if( b_fmt_src || b_fmt_dst )
    {
        ass_set_frame_size( p_sys->p_renderer, p_fmt_dst->i_visible_width, p_fmt_dst->i_visible_height );
#if LIBASS_VERSION > 0x01010000
        ass_set_storage_size( p_sys->p_renderer, p_fmt_src->i_visible_width, p_fmt_src->i_visible_height );
#endif
        const double src_ratio = (double)p_fmt_src->i_visible_width / p_fmt_src->i_visible_height;
        const double dst_ratio = (double)p_fmt_dst->i_visible_width / p_fmt_dst->i_visible_height;
#if LIBASS_VERSION >= 0x01020000
        ass_set_pixel_aspect( p_sys->p_renderer, dst_ratio / src_ratio );
#else
        ass_set_aspect_ratio( p_sys->p_renderer, dst_ratio / src_ratio, 1 );
#endif
    }

    /* */
    const vlc_tick_t i_stream_date = p_spusys->i_pts + (cfg->pts - p_subpic->i_start);
#ifdef HAVE_ASS_COMPOSITOR
    if( !p_sys->p_compositor && p_sys->b_lazy_compositor && IsHdrFormat( p_fmt_dst ) )
    {
        p_sys->b_lazy_compositor = false;
        p_sys->p_compositor = ass_compositor_new( p_sys->p_renderer, ASS_PIXFMT_RGBA8 );
        if( p_sys->p_compositor )
            ass_track_set_feature( p_sys->p_track, ASS_FEATURE_COLOR_GLYPHS,
                                   p_sys->b_color_glyphs );
    }
    if( p_sys->p_compositor )
    {
        CompositorUpdate( p_sys, p_subpic, p_fmt_dst, b_fmt_src || b_fmt_dst, i_stream_date );
        vlc_mutex_unlock( &p_sys->lock );
        return;
    }
#endif
    int i_changed;
    ASS_Image *p_img = ass_render_frame( p_sys->p_renderer, p_sys->p_track,
                                         MS_FROM_VLC_TICK( i_stream_date ), &i_changed );

    if( !i_changed && !b_fmt_src && !b_fmt_dst &&
        (p_img != NULL) == (!vlc_spu_regions_is_empty(&p_subpic->regions)) )
    {
        vlc_mutex_unlock( &p_sys->lock );
        return;
    }

    vlc_spu_regions_Clear( &p_subpic->regions );

    /* */
    p_subpic->i_original_picture_height = p_fmt_dst->i_visible_height;
    p_subpic->i_original_picture_width = p_fmt_dst->i_visible_width;

    /* XXX to improve efficiency we merge regions that are close minimizing
     * the lost surface.
     * libass tends to create a lot of small regions and thus spu engine
     * reinstanciate a lot the scaler, and as we do not support subpel blending
     * it looks ugly (text unaligned).
     */
    rectangle_t region[4];
    const int i_region = BuildRegions( region, ARRAY_SIZE(region), p_img, p_fmt_dst->i_width, p_fmt_dst->i_height );

    if( i_region <= 0 )
    {
        vlc_mutex_unlock( &p_sys->lock );
        return;
    }

    /* Allocate the regions and draw them */
    video_format_t fmt_region = RegionFormat( p_fmt_dst, p_sys->p_track );
    for( int i = 0; i < i_region; i++ )
    {
        subpicture_region_t *r;

        /* */
        fmt_region.i_width =
        fmt_region.i_visible_width  = region[i].x1 - region[i].x0;
        fmt_region.i_height =
        fmt_region.i_visible_height = region[i].y1 - region[i].y0;

        r = subpicture_region_New( &fmt_region );
        if( !r )
            break;
        r->b_absolute = true; r->b_in_window = false;
        r->i_x = region[i].x0;
        r->i_y = region[i].y0;
        r->i_align = SUBPICTURE_ALIGN_TOP | SUBPICTURE_ALIGN_LEFT;

        /* */
        RegionDraw( r, p_img );

        /* */
        vlc_spu_regions_push(&p_subpic->regions, r);
    }
    vlc_mutex_unlock( &p_sys->lock );

}

#ifdef HAVE_ASS_COMPOSITOR
static void ConvertColor( float rgb[3], ASS_ColorSource source, ASS_RegionRole role, void *p_track )
{
    /* Everything else already is sRGB */
    if( source == ASS_COLOR_SCRIPT && role == ASS_ROLE_TYPESETTING )
        ass_track_color_to_sdr( p_track, rgb );
}

/* Convert from the declared SDR color space to sRGB. All SDR curves are treated as the same. */
static void ConvertGenericColor( float rgb[3], ASS_ColorSource source, ASS_RegionRole role,
                                 void *p_data )
{
    /* Linear RGB to BT.709. All of them have the same white point. */
    static const float bt2020[3][3] = {
        {  1.660491f, -0.587641f, -0.072850f },
        { -0.124550f,  1.132900f, -0.008349f },
        { -0.018151f, -0.100579f,  1.118730f },
    };
    static const float display_p3[3][3] = {
        {  1.224940f, -0.224940f,  0.000000f },
        { -0.042057f,  1.042057f,  0.000000f },
        { -0.019638f, -0.078636f,  1.098274f },
    };
    static const float bt601_525[3][3] = {
        {  0.939542f,  0.050181f,  0.010277f },
        {  0.017772f,  0.965793f,  0.016435f },
        { -0.001622f, -0.004370f,  1.005991f },
    };
    static const float bt601_625[3][3] = {
        {  1.044043f, -0.044043f,  0.000000f },
        {  0.000000f,  1.000000f,  0.000000f },
        {  0.000000f,  0.011793f,  0.988207f },
    };
    const ASS_Track *p_track = p_data;
    const float (*matrix)[3] = NULL;
    float linear[3];

    VLC_UNUSED( role );
    if( source != ASS_COLOR_SCRIPT )
        return;

    switch( p_track->ColorPrimaries )
    {
        case ASS_PRIMARIES_BT2020:      matrix = bt2020; break;
        case ASS_PRIMARIES_DISPLAY_P3:  matrix = display_p3; break;
        case ASS_PRIMARIES_BT601_525:   matrix = bt601_525; break;
        case ASS_PRIMARIES_BT601_625:   matrix = bt601_625; break;
        default:                        break;
    }
    if( !matrix && p_track->TransferFunction != ASS_TRANSFER_LINEAR )
        return;

    for( int i = 0; i < 3; i++ )
    {
        if( p_track->TransferFunction == ASS_TRANSFER_LINEAR )
            linear[i] = rgb[i];
        else
            linear[i] = rgb[i] > 0.04045f ? powf( ( rgb[i] + 0.055f ) / 1.055f, 2.4f )
                                          : rgb[i] / 12.92f;
    }
    for( int i = 0; i < 3; i++ )
    {
        float val = matrix ? matrix[i][0] * linear[0] + matrix[i][1] * linear[1] +
                             matrix[i][2] * linear[2] : linear[i];
        val = VLC_CLIP( val, 0.f, 1.f );
        rgb[i] = val > 0.0031308f ? 1.055f * powf( val, 1 / 2.4f ) - 0.055f : 12.92f * val;
    }
}

static void CompositorClearPictures( decoder_sys_t *p_sys )
{
    for( size_t i = 0; i < p_sys->i_pictures; i++ )
        picture_Release( p_sys->p_pictures[i].p_picture );
    free( p_sys->p_pictures );
    p_sys->p_pictures = NULL;
    p_sys->i_pictures = 0;
}

static void CompositorDestroyPicture( picture_t *p_picture )
{
    ass_frame_unref( p_picture->p_sys );
}

/* The picture uses the pixels of the region, so it keeps the frame */
static picture_t *CompositorPicture( const ASS_Frame *p_frame, const ASS_Region *p_region,
                                     video_format_t fmt )
{
    fmt.i_width  = fmt.i_visible_width  = p_region->w;
    fmt.i_height = fmt.i_visible_height = p_region->h;
    const picture_resource_t res = {
        .p_sys = (void *)p_frame,
        .pf_destroy = CompositorDestroyPicture,
        .p[0] = {
            .p_pixels = (uint8_t *)p_region->bitmap,
            .i_lines = p_region->h,
            .i_pitch = p_region->stride,
        },
    };
    picture_t *p_picture = picture_NewFromResource( &fmt, &res );
    if( p_picture )
        ass_frame_ref( p_frame );
    return p_picture;
}

static void CompositorUpdate( decoder_sys_t *p_sys, subpicture_t *p_subpic,
                              const video_format_t *p_fmt_dst, bool b_fmt_changed,
                              vlc_tick_t i_date )
{
    const bool b_hdr_dst = IsHdrFormat( p_fmt_dst );
    const bool b_hdr_track = p_sys->p_track->TransferFunction == ASS_TRANSFER_PQ ||
                             p_sys->p_track->TransferFunction == ASS_TRANSFER_HLG;
    const bool b_generic = p_sys->p_track->ColorMatch == ASS_COLOR_MATCH_GENERIC;

    /* Spec §6.2 Row 3: SDR scripts with declared primaries or Linear transfer
     * convert on HDR video, while staying untouched on SDR video. */
    if( !b_hdr_track && !b_generic && HasDeclaredSdrColorSpace( p_sys->p_track ) &&
        b_hdr_dst != p_sys->b_last_hdr )
    {
        ass_compositor_set_color_func( p_sys->p_compositor,
                                       b_hdr_dst ? ConvertGenericColor : NULL,
                                       p_sys->p_track );
    }

    int i_changed;
    const ASS_Frame *p_frame = ass_compositor_render( p_sys->p_compositor, p_sys->p_track,
                                                      MS_FROM_VLC_TICK( i_date ), &i_changed );
    if( !p_frame )
    {
        vlc_spu_regions_Clear( &p_subpic->regions );
        p_sys->p_last_subpic = NULL;
        p_sys->b_last_hdr = b_hdr_dst;
        return;
    }

    const bool b_cache_changed = p_sys->i_last_width != p_fmt_dst->i_visible_width ||
                                 p_sys->i_last_height != p_fmt_dst->i_visible_height ||
                                 p_sys->i_last_sar_num != p_fmt_dst->i_sar_num ||
                                 p_sys->i_last_sar_den != p_fmt_dst->i_sar_den ||
                                 p_sys->b_last_hdr != b_hdr_dst;

    if( !i_changed && !b_fmt_changed && !b_cache_changed &&
        p_sys->p_last_subpic == p_subpic &&
        (p_frame->regions != NULL) == !vlc_spu_regions_is_empty( &p_subpic->regions ) )
    {
        ass_frame_unref( p_frame );
        return;
    }

    vlc_spu_regions_Clear( &p_subpic->regions );
    p_subpic->i_original_picture_height = p_fmt_dst->i_visible_height;
    p_subpic->i_original_picture_width = p_fmt_dst->i_visible_width;

    if( b_cache_changed )
        CompositorClearPictures( p_sys );
    p_sys->i_last_width   = p_fmt_dst->i_visible_width;
    p_sys->i_last_height  = p_fmt_dst->i_visible_height;
    p_sys->i_last_sar_num = p_fmt_dst->i_sar_num;
    p_sys->i_last_sar_den = p_fmt_dst->i_sar_den;
    p_sys->b_last_hdr     = b_hdr_dst;

    size_t i_count = 0;
    for( const ASS_Region *r = p_frame->regions; r; r = r->next )
        i_count++;
    struct region_picture *p_pictures = i_count ? vlc_alloc( i_count, sizeof(*p_pictures) ) : NULL;
    video_format_t fmt_region = RegionFormat( p_fmt_dst, p_sys->p_track );
    fmt_region.alpha_mode = ALPHA_MODE_PREMULTIPLIED;
    size_t i_pictures = 0;
    size_t i_pushed = 0;

    for( const ASS_Region *r = p_frame->regions; r && p_pictures; r = r->next )
    {
        picture_t *p_picture = NULL;
        for( size_t i = 0; i < p_sys->i_pictures && !p_picture; i++ )
            if( p_sys->p_pictures[i].id == r->id )
                p_picture = picture_Hold( p_sys->p_pictures[i].p_picture );
        if( !p_picture )
            p_picture = CompositorPicture( p_frame, r, fmt_region );
        if( !p_picture )
            break;
        p_pictures[i_pictures++] = (struct region_picture) { r->id, p_picture };

        subpicture_region_t *p_region = subpicture_region_ForPicture( p_picture );
        if( !p_region )
            break;
        p_region->b_absolute = true; p_region->b_in_window = false;
        p_region->i_x = r->dst_x;
        p_region->i_y = r->dst_y;
        p_region->i_align = SUBPICTURE_ALIGN_TOP | SUBPICTURE_ALIGN_LEFT;
        vlc_spu_regions_push( &p_subpic->regions, p_region );
        i_pushed++;
    }
    ass_frame_unref( p_frame );

    CompositorClearPictures( p_sys );
    p_sys->p_pictures = p_pictures;
    p_sys->i_pictures = i_pictures;
    p_sys->p_last_subpic = ( i_pushed == i_count ) ? p_subpic : NULL;
}
#endif

static void SubpictureDestroy( subpicture_t *p_subpic )
{
    libass_spu_updater_sys_t *p_spusys = p_subpic->updater.sys;

#ifdef HAVE_ASS_COMPOSITOR
    vlc_mutex_lock( &p_spusys->p_dec_sys->lock );
    if( p_spusys->p_dec_sys->p_last_subpic == p_subpic )
        p_spusys->p_dec_sys->p_last_subpic = NULL;
    vlc_mutex_unlock( &p_spusys->p_dec_sys->lock );
#endif
    DecSysRelease( p_spusys->p_dec_sys );
    free( p_spusys );
}

static rectangle_t r_create( int x0, int y0, int x1, int y1 )
{
    rectangle_t r = { x0, y0, x1, y1 };
    return r;
}
static rectangle_t r_img( const ASS_Image *p_img )
{
    return r_create( p_img->dst_x, p_img->dst_y, p_img->dst_x+p_img->w, p_img->dst_y+p_img->h );
}
static void r_add( rectangle_t *r, const rectangle_t *n )
{
    r->x0 = __MIN( r->x0, n->x0 );
    r->y0 = __MIN( r->y0, n->y0 );
    r->x1 = __MAX( r->x1, n->x1 );
    r->y1 = __MAX( r->y1, n->y1 );
}
static int r_surface( const rectangle_t *r )
{
    return (r->x1-r->x0) * (r->y1-r->y0);
}
static bool r_overlap( const rectangle_t *a, const rectangle_t *b, int i_dx, int i_dy )
{
    return  __MAX(a->x0-i_dx, b->x0) < __MIN( a->x1+i_dx, b->x1 ) &&
            __MAX(a->y0-i_dy, b->y0) < __MIN( a->y1+i_dy, b->y1 );
}

static int BuildRegions( rectangle_t *p_region, int i_max_region, ASS_Image *p_img_list, int i_width, int i_height )
{
    ASS_Image *p_tmp;
    int i_count;

#ifdef DEBUG_REGION
    int64_t i_ck_start = vlc_tick_now();
#endif

    for( p_tmp = p_img_list, i_count = 0; p_tmp != NULL; p_tmp = p_tmp->next )
        if( p_tmp->w > 0 && p_tmp->h > 0 )
            i_count++;
    if( i_count <= 0 )
        return 0;

    ASS_Image **pp_img = calloc( i_count, sizeof(*pp_img) );
    if( !pp_img )
        return 0;

    for( p_tmp = p_img_list, i_count = 0; p_tmp != NULL; p_tmp = p_tmp->next )
        if( p_tmp->w > 0 && p_tmp->h > 0 )
            pp_img[i_count++] = p_tmp;

    /* */
    const int i_w_inc = __MAX( ( i_width + 49 ) / 50, 32 );
    const int i_h_inc = __MAX( ( i_height + 99 ) / 100, 32 );
    int i_maxh = i_w_inc;
    int i_maxw = i_h_inc;
    int i_region;
    rectangle_t region[i_max_region+1];

    i_region = 0;
    for( int i_used = 0; i_used < i_count; )
    {
        int n;
        for( n = 0; n < i_count; n++ )
        {
            if( pp_img[n] )
                break;
        }
        assert( i_region < i_max_region + 1 );
        region[i_region++] = r_img( pp_img[n] );
        pp_img[n] = NULL; i_used++;

        bool b_ok;
        do {
            b_ok = false;
            for( n = 0; n < i_count; n++ )
            {
                ASS_Image *p_img = pp_img[n];
                if( !p_img )
                    continue;
                rectangle_t r = r_img( p_img );

                int k;
                int i_best = -1;
                int i_best_s = INT_MAX;
                for( k = 0; k < i_region; k++ )
                {
                    if( !r_overlap( &region[k], &r, i_maxw, i_maxh ) )
                        continue;
                    int s = r_surface( &r );
                    if( s < i_best_s )
                    {
                        i_best_s = s;
                        i_best = k;
                    }
                }
                if( i_best >= 0 )
                {
                    r_add( &region[i_best], &r );
                    pp_img[n] = NULL; i_used++;
                    b_ok = true;
                }
            }
        } while( b_ok );

        if( i_region > i_max_region )
        {
            int i_best_i = -1;
            int i_best_j = -1;
            int i_best_ds = INT_MAX;

            /* merge best */
            for( int i = 0; i < i_region; i++ )
            {
                for( int j = i+1; j < i_region; j++ )
                {
                    rectangle_t rect = region[i];
                    r_add( &rect, &region[j] );
                    int ds = r_surface( &rect ) - r_surface( &region[i] ) - r_surface( &region[j] );

                    if( ds < i_best_ds )
                    {
                        i_best_i = i;
                        i_best_j = j;
                        i_best_ds = ds;
                    }
                }
            }
#ifdef DEBUG_REGION
            msg_Err( p_spu, "Merging %d and %d", i_best_i, i_best_j );
#endif
            if( i_best_j >= 0 && i_best_i >= 0 )
            {
                r_add( &region[i_best_i], &region[i_best_j] );

                if( i_best_j+1 < i_region )
                    memmove( &region[i_best_j], &region[i_best_j+1], sizeof(*region) * ( i_region - (i_best_j+1)  ) );
                i_region--;
            }
        }
    }

    /* */
    for( int n = 0; n < i_region; n++ )
        p_region[n] = region[n];

#ifdef DEBUG_REGION
    int64_t i_ck_time = vlc_tick_now() - i_ck_start;
    msg_Err( p_spu, "ASS: %d objects merged into %d region in %d micros", i_count, i_region, (int)(i_ck_time) );
#endif

    free( pp_img );

    return i_region;
}

static void RegionDraw( subpicture_region_t *p_region, ASS_Image *p_img )
{
    const plane_t *p = &p_region->p_picture->p[0];
    const int i_x = p_region->i_x;
    const int i_y = p_region->i_y;
    const int i_width  = p_region->p_picture->format.i_width;
    const int i_height = p_region->p_picture->format.i_height;

    memset( p->p_pixels, 0x00, p->i_pitch * p->i_visible_lines );
    for( ; p_img != NULL; p_img = p_img->next )
    {
        int i_dst_x = p_img->dst_x - i_x;
        int i_dst_y = p_img->dst_y - i_y;
        if( i_dst_x < 0 || i_dst_x + p_img->w > i_width ||
            i_dst_y < 0 || i_dst_y + p_img->h > i_height )
            continue;

        /* /!\ Bogus alpha channel is inverted */
        const unsigned a = (~p_img->color      )&0xff;
        if( a == 0 )
            continue;

        const unsigned r = (p_img->color >> 24)&0xff;
        const unsigned g = (p_img->color >> 16)&0xff;
        const unsigned b = (p_img->color >>  8)&0xff;

        const uint8_t *srcrow = p_img->bitmap;
        int i_pitch_src = p_img->stride;
        int i_pitch_dst = p->i_pitch;
        uint8_t *dstrow = &p->p_pixels[i_dst_y * i_pitch_dst + 4 * i_dst_x];

        for( int y = 0; y < p_img->h; y++ )
        {
            const uint8_t *src = srcrow;
            uint8_t *dst = dstrow;

            for( int x = 0; x < p_img->w; x++ )
            {
                unsigned opacity = *src++; /* 1 Bpp channel */
                if( opacity != 0 ) /* we need to blend only non transparent content */
                {
                    unsigned i_an = a * opacity / 255U;
                    unsigned i_ao = dst[3];
                    if( i_ao == 0 )
                    {
                        dst[0] = r;
                        dst[1] = g;
                        dst[2] = b;
                        dst[3] = i_an;
                    }
                    else
                    {
                        unsigned i_ani = 255 - i_an;
                        dst[3] = 255 - (255 - i_ao) * i_ani / 255;
                        if( dst[3] != 0 )
                        {
                            unsigned i_aoni = i_ao * i_ani / 255;
                            dst[0] = ( dst[0] * i_aoni + r * i_an ) / dst[3];
                            dst[1] = ( dst[1] * i_aoni + g * i_an ) / dst[3];
                            dst[2] = ( dst[2] * i_aoni + b * i_an ) / dst[3];
                        }
                    }
                }
                dst += 4;
            }
            srcrow += i_pitch_src;
            dstrow += i_pitch_dst;
        }
    }

#ifdef DEBUG_REGION
    /* XXX Draw a box for debug */
#define P(x,y) ((uint32_t*)&p->p_pixels[(y)*p->i_pitch + 4*(x)])
    for( int y = 0; y < p->i_lines; y++ )
        *P(0,y) = *P(p->i_visible_pitch/4-1,y) = 0xff000000;
    for( int x = 0; x < p->i_visible_pitch; x++ )
        *P(x/4,0) = *P(x/4,p->i_visible_lines-1) = 0xff000000;
#undef P
#endif
}

/* Patch [Script Info] aiming old and custom rendering engine
 * See #27771 */
static void OldEngineClunkyRollInfoPatch( decoder_t *p_dec, ASS_Track *p_track )
{
    if( !p_dec->fmt_in->i_extra )
        return;

    stream_t *p_memstream = vlc_stream_MemoryNew( p_dec, p_dec->fmt_in->p_extra,
                                                  p_dec->fmt_in->i_extra, true );
    if (unlikely(!p_memstream))
        return;

    char *s = vlc_stream_ReadLine( p_memstream );
    unsigned playres[2] = {0, 0};
    bool b_hotfix = false;
    if( s && !strncmp( s, "[Script Info]", 13 ) )
    {
        free( s );
        for( ;; )
        {
            s = vlc_stream_ReadLine( p_memstream );
            if( !s || *s == '[' /* Next section */ )
            {
                break;
            }
            else if( !strncmp( s, "PlayResX: ", 10 ) ||
                     !strncmp( s, "PlayResY: ", 10 ) )
            {
                playres[s[7] - 'X'] = atoi( &s[9] );
            }
            else if( !strncmp( s, "Original Script: ", 17 ) )
            {
                b_hotfix = !!strstr( s, "[http://www.crunchyroll.com/user/" );
                if( !b_hotfix )
                    break;
            }
            else if( !strncmp( s, "LayoutRes", 9 ) ||
                     !strncmp( s, "ScaledBorderAndShadow:", 22  ) )
            {
                /* They can still have fixed their mess in the future. Tell me, Marty. */
                b_hotfix = false;
                break;
            }
            free( s );
        }
    }
    free( s );
    vlc_stream_Delete( p_memstream );
    if( b_hotfix && playres[0] && playres[1] )
    {
	msg_Dbg( p_dec,"patching script info for custom rendering engine "
                       "(built against libass 0x%X)", LIBASS_VERSION );
        /* Only modify struct _before_ any ass_process_chunk calls
           (see ass_types.h documentation for when modifications are allowed) */
        p_track->ScaledBorderAndShadow = 1;
        p_track->YCbCrMatrix = YCBCR_NONE;
#if LIBASS_VERSION >= 0x01600020
        p_track->LayoutResX = playres[0];
        p_track->LayoutResY = playres[1];
#endif
    }
}
