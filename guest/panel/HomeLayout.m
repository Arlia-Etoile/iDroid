// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <string.h>

// SpringBoard keeps a layout of the Home Screen, the dock and the App Library for each iPhone's
// screen (24B156) and gives a screen of any other size a smaller iPhone's: 360x800 points gets
// that of 320x693, with 56 point icons and margins that line up with nothing. The iPhones'
// numbers grow evenly with the width, so on such a screen compute each number from those of
// two iPhones, at the screen's own width, and let the rows share the height that is there.
struct Size { double width, height; };
struct Edges { double top, left, bottom, right; };
struct Image { struct Size size; double scale, radius; };

#define SEND(type, ...) ((type(*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
static SEL sel(const char *name) { return sel_registerName(name); }
static id get(id object, const char *name) { return SEND(id)(object, sel(name)); }

// The types of the iPhone 14 zoomed (320x693), the 14 (390x844) and the 14 Plus (428x926).
static const struct { unsigned long type; double width; } phones[] = {{16, 320}, {17, 390}, {19, 428}};
static struct Size screen;  // in points, upright
static double pixels;       // of one point
static int below = -1;      // the phone to start from; -1: a screen SpringBoard knows
static BOOL known;          // the values above are set
static id (*originalInit)(id, SEL, unsigned long, unsigned long);
static id (*originalLayout)(id, SEL, id);

// The numbers of a configuration, by the names of their getter and setter.
struct Field { const char *get, *set; unsigned count; };
static const struct Field listFields[] = {
  {"portraitLayoutInsets", "setPortraitLayoutInsets:", 4},
  {"portraitAdditionalWidgetLayoutInsets", "setPortraitAdditionalWidgetLayoutInsets:", 4},
  {"widgetContentMargins", "setWidgetContentMargins:", 4},
};
static const struct Field rootFields[] = {
  {"dockViewHeight", "setDockViewHeight:", 1},
  {"dockBackgroundViewCornerRadius", "setDockBackgroundViewCornerRadius:", 1},
  {"dockBackgroundViewInsets", "setDockBackgroundViewInsets:", 4},
  {"dockListViewInsets", "setDockListViewInsets:", 4},
  {"pageControlVerticalOffset", "setPageControlVerticalOffset:", 1},
};
static const struct Field libraryFields[] = {
  {"portraitCategoryPodIconSpacing", "setPortraitCategoryPodIconSpacing:", 2},
  {"expandedCategoryPodIconSpacing", "setExpandedCategoryPodIconSpacing:", 2},
};
static const char *const gridSizes[] = {
  "SBHIconGridSizeClassDefault", "SBHIconGridSizeClassSmall", "SBHIconGridSizeClassMedium",
  "SBHIconGridSizeClassLarge", "SBHIconGridSizeClassExtraLargePortrait",
};
#define COUNT(a) (int)(sizeof(a) / sizeof(*(a)))

static double mix(double a, double b, double t) {
  return __builtin_round((a + (b - a) * t) * pixels) / pixels;
}

static void blend(id a, id b, const struct Field *field, int count, double t) {
  for (; count--; ++field) {
    SEL getter = sel(field->get), setter = sel(field->set);
    if (field->count == 1) {
      SEND(void, double)(a, setter, mix(SEND(double)(a, getter), SEND(double)(b, getter), t));
    } else if (field->count == 2) {
      struct Size x = SEND(struct Size)(a, getter), y = SEND(struct Size)(b, getter);
      SEND(void, struct Size)(a, setter, (struct Size){mix(x.width, y.width, t), mix(x.height, y.height, t)});
    } else {
      struct Edges x = SEND(struct Edges)(a, getter), y = SEND(struct Edges)(b, getter);
      SEND(void, struct Edges)(a, setter, (struct Edges){mix(x.top, y.top, t), mix(x.left, y.left, t),
                                                         mix(x.bottom, y.bottom, t), mix(x.right, y.right, t)});
    }
  }
}

static id configuration(unsigned long type, unsigned long options, id location) {
  id provider = originalInit(get((id)NSClassFromString(@"SBHDefaultIconListLayoutProvider"), "alloc"),
                             sel("initWithScreenType:layoutOptions:"), type, options);
  id layout = originalLayout(provider, sel("makeLayoutForIconLocation:"), location);
  id made = SEND(BOOL, SEL)(layout, sel("respondsToSelector:"), sel("layoutConfiguration"))
      ? get(get(get(layout, "layoutConfiguration"), "copy"), "autorelease") : nil;
  get(provider, "release");
  return made;
}
static struct Size listSize(id config) {
  return SEND(struct Size)(config, sel("portraitListSizeForIconSpacingCalculation"));
}

static id blended(unsigned long options, id location) {
  id a = configuration(phones[below].type, options, location), b = configuration(phones[below + 1].type, options, location);
  if (!a || !b) return nil;
  double t = (screen.width - phones[below].width) / (phones[below + 1].width - phones[below].width);
  blend(a, b, listFields, COUNT(listFields), t);
  blend(get(a, "rootFolderVisualConfiguration"), get(b, "rootFolderVisualConfiguration"), rootFields, COUNT(rootFields), t);
  blend(get(a, "appLibraryVisualConfiguration"), get(b, "appLibraryVisualConfiguration"), libraryFields, COUNT(libraryFields), t);
  SEND(void, double)(get(a, "sidebarVisualConfiguration"), sel("setContentWidth:"), screen.width);
  // The whole screen in most places, a folder's in the App Library, nothing in others.
  struct Size x = listSize(a), y = listSize(b);
  x = x.width == phones[below].width ? screen : (struct Size){mix(x.width, y.width, t), mix(x.height, y.height, t)};
  SEND(void, struct Size)(a, sel("setPortraitListSizeForIconSpacingCalculation:"), x);
  double icon = 0;
  for (int i = 0; i < COUNT(gridSizes); ++i) {
    id *name = dlsym(RTLD_DEFAULT, gridSizes[i]);
    if (!name) continue;
    struct Image x = SEND(struct Image, id)(a, sel("iconImageInfoForGridSizeClass:"), *name);
    struct Image y = SEND(struct Image, id)(b, sel("iconImageInfoForGridSizeClass:"), *name);
    if (!(x.size.width > 0) || !(y.size.width > 0)) continue;
    x.size = (struct Size){mix(x.size.width, y.size.width, t), mix(x.size.height, y.size.height, t)};
    x.radius += (y.radius - x.radius) * t;
    if (i == 0) {
      // The cache keeps icons for 57 to 60 points, 61 to 64 and so on, and never finds one of
      // 60.67: every start would draw the whole Home Screen's anew.
      x.size = (struct Size){__builtin_round(x.size.width), __builtin_round(x.size.height)};
      icon = x.size.height;
    }
    SEND(void, struct Image, id)(a, sel("setIconImageInfo:forGridSizeClass:"), x, *name);
  }
  struct Edges in = SEND(struct Edges)(a, sel("portraitLayoutInsets"));
  // The App Library is as wide as its icons, spaces and margins. Each of them was rounded, and a
  // page a point wider than the screen scrolls sideways, and drags the Home Screen's pages along.
  id library = get(a, "appLibraryVisualConfiguration");
  unsigned long columns = SEND(unsigned long)(a, sel("numberOfPortraitColumns"));
  double most = columns > 1 ? (screen.width - in.left - in.right - columns * icon) / (columns - 1) : 0;
  for (int i = 0; most > 0 && i < COUNT(libraryFields); ++i) {
    struct Size space = SEND(struct Size)(library, sel(libraryFields[i].get));
    if (space.width <= most) continue;
    space.width = __builtin_floor(most * pixels) / pixels;
    SEND(void, struct Size)(library, sel(libraryFields[i].set), space);
  }
  // A short screen has fewer rows rather than icons over each other's names.
  unsigned long rows = SEND(unsigned long)(a, sel("numberOfPortraitRows"));
  if (rows == 6) {
    while (rows > 4 && (screen.height - in.top - in.bottom) / rows < icon + 18) --rows;
    SEND(void, unsigned long)(a, sel("setNumberOfPortraitRows:"), rows);
  }
  return a;
}

static id layoutHere(id self, SEL cmd, id location) {
  id layout = originalLayout(self, cmd, location);
  if (below < 0 || !layout || SEND(unsigned long)(self, sel("screenType")) != phones[below].type) return layout;
  id config = blended(SEND(unsigned long)(self, sel("layoutOptions")), location);
  if (!config) return layout;
  id made = SEND(id, id)(get((id)object_getClass(layout), "alloc"), sel("initWithLayoutConfiguration:"), config);
  return get(made, "autorelease");
}

static id initHere(id self, SEL cmd, unsigned long type, unsigned long options) {
  if (!known) {
    known = YES;
    id main = get((id)NSClassFromString(@"UIScreen"), "mainScreen");
    struct Edges b = SEND(struct Edges)(main, sel("bounds"));  // x, y, width, height
    double width = b.bottom < b.right ? b.bottom : b.right, height = b.bottom < b.right ? b.right : b.bottom;
    id *root = dlsym(RTLD_DEFAULT, "SBIconLocationRoot");
    struct Size own = root ? listSize(configuration(type, options, *root)) : (struct Size){width, height};
    if (width >= 300 && height >= width * 1.7 && own.width > 0 && (own.width != width || own.height != height)) {
      screen = (struct Size){width, height};
      pixels = SEND(double)(main, sel("scale"));
      below = width < phones[1].width ? 0 : 1;
    }
  }
  return originalInit(self, cmd, below >= 0 ? phones[below].type : type, options);
}

// Every setter that blended() uses is there.
static BOOL settable(const char *name, const struct Field *field, int count) {
  Class c = NSClassFromString(SEND(id, const char *)((id)NSClassFromString(@"NSString"), sel("stringWithUTF8String:"), name));
  while (c && count && class_getInstanceMethod(c, sel(field->get)) && class_getInstanceMethod(c, sel(field->set))) ++field, --count;
  return c && !count;
}

__attribute__((constructor)) static void installHomeLayout(void) {
  @autoreleasepool {
    Class provider = NSClassFromString(@"SBHDefaultIconListLayoutProvider");
    Method init = class_getInstanceMethod(provider, sel("initWithScreenType:layoutOptions:"));
    Method make = class_getInstanceMethod(provider, sel("makeLayoutForIconLocation:"));
    static const struct Field others[] = {
      {"iconImageInfoForGridSizeClass:", "setIconImageInfo:forGridSizeClass:", 0},
      {"portraitListSizeForIconSpacingCalculation", "setPortraitListSizeForIconSpacingCalculation:", 0},
      {"numberOfPortraitRows", "setNumberOfPortraitRows:", 0},
      {"numberOfPortraitColumns", "setNumberOfPortraitColumns:", 0},
    };
    static const struct Field side = {"contentWidth", "setContentWidth:", 0};
    if (!init || strcmp(method_getTypeEncoding(init), "@32@0:8Q16Q24") ||
        !make || strcmp(method_getTypeEncoding(make), "@24@0:8@16") ||
        !settable("SBIconListGridLayoutConfiguration", listFields, COUNT(listFields)) ||
        !settable("SBIconListGridLayoutConfiguration", others, COUNT(others)) ||
        !settable("SBHRootFolderVisualConfiguration", rootFields, COUNT(rootFields)) ||
        !settable("SBHAppLibraryVisualConfiguration", libraryFields, COUNT(libraryFields)) ||
        !settable("SBHSidebarVisualConfiguration", &side, 1)) return;
    originalLayout = (void *)method_setImplementation(make, (IMP)layoutHere);
    originalInit = (void *)method_setImplementation(init, (IMP)initHere);
  }
}
