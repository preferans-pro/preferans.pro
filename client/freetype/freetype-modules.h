/*
 * The modules of FreeType the client registers (FT_CONFIG_MODULES_H, see client/CMakeLists.txt), in place of
 * freetype/config/ftmodule.h: the TrueType driver of its fonts (DejaVu Sans, and the icons, which the build turns into
 * TrueType outlines: subset_font.py), with the tables it reads, the auto-hinter of the light hinting, and the smooth
 * renderer. The linker leaves the others out.
 */
FT_USE_MODULE(FT_Module_Class, autofit_module_class)
FT_USE_MODULE(FT_Driver_ClassRec, tt_driver_class)
FT_USE_MODULE(FT_Module_Class, sfnt_module_class)
FT_USE_MODULE(FT_Renderer_Class, ft_smooth_renderer_class)
