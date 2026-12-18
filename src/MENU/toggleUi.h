#ifdef PLATFORM_PC
/* items1.h declares these extern; modern compilers reject the static redefinition. */
#define TOGGLEUI_STORAGE
#else
#define TOGGLEUI_STORAGE static
#endif
TOGGLEUI_STORAGE char secondaryTitleEnabled;
TOGGLEUI_STORAGE char itemCategoryIconsEnabled;
TOGGLEUI_STORAGE char statusCommandState;

/**
 * Toggles the display of the secondary title, the category icons,
 * and the status command.
 */
static void toggleMenuUi(char state)
{
    secondaryTitleEnabled = state;
    itemCategoryIconsEnabled = state;
    statusCommandState = state;
}
