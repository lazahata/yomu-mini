/* FreeInkFont curated module list: TrueType (+GX variations) and OpenType CFF
 * via sfnt + psaux, plus the smooth (anti-aliased) renderer always; everything
 * else is opt-in. psnames (FREEINK_FONT_ENABLE_PSNAMES) serves glyph-NAME
 * lookups (FT_Get_Glyph_Name / AGL Unicode synthesis), which a codepoint-driven
 * cmap renderer never performs. */
#if FREEINK_FONT_ENABLE_PSNAMES
FT_USE_MODULE( FT_Module_Class, psnames_module_class )
#endif
FT_USE_MODULE( FT_Module_Class, psaux_module_class )
FT_USE_MODULE( FT_Module_Class, sfnt_module_class )
FT_USE_MODULE( FT_Driver_ClassRec, tt_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, cff_driver_class )
FT_USE_MODULE( FT_Renderer_Class, ft_smooth_renderer_class )
#if FREEINK_FONT_ENABLE_MONOCHROME
FT_USE_MODULE( FT_Renderer_Class, ft_raster1_renderer_class )
#endif
#if FREEINK_FONT_ENABLE_AUTOHINT
FT_USE_MODULE( FT_Module_Class, autofit_module_class )
#endif
