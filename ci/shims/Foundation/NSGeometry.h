#pragma once
/* Shim for runners whose iOS 27.x SDK dropped Foundation/NSGeometry.h
 * while Foundation.h and NSKeyedArchiver.h still include it under
 * TARGET_OS_OSX. The types are CoreGraphics' under NS names. */
#import <Foundation/NSObject.h>
#import <CoreGraphics/CGGeometry.h>

typedef CGPoint NSPoint;
typedef NSPoint *NSPointPointer;
typedef CGSize NSSize;
typedef NSSize *NSSizePointer;
typedef CGRect NSRect;
typedef CGRect *NSRectPointer;

typedef struct {
    CGFloat top;
    CGFloat left;
    CGFloat bottom;
    CGFloat right;
} NSEdgeInsets;
typedef NSEdgeInsets *NSEdgeInsetsPointer;

static inline NSPoint NSMakePoint(CGFloat x, CGFloat y) {
    NSPoint p;
    p.x = x;
    p.y = y;
    return p;
}
static inline NSSize NSMakeSize(CGFloat width, CGFloat height) {
    NSSize s;
    s.width = width;
    s.height = height;
    return s;
}
static inline NSRect NSMakeRect(CGFloat x, CGFloat y, CGFloat width, CGFloat height) {
    NSRect r;
    r.origin.x = x;
    r.origin.y = y;
    r.size.width = width;
    r.size.height = height;
    return r;
}
static inline NSEdgeInsets NSMakeEdgeInsets(CGFloat top, CGFloat left, CGFloat bottom, CGFloat right) {
    NSEdgeInsets e;
    e.top = top;
    e.left = left;
    e.bottom = bottom;
    e.right = right;
    return e;
}

static inline CGFloat NSMinX(NSRect rect) { return CGRectGetMinX(rect); }
static inline CGFloat NSMinY(NSRect rect) { return CGRectGetMinY(rect); }
static inline CGFloat NSMaxX(NSRect rect) { return CGRectGetMaxX(rect); }
static inline CGFloat NSMaxY(NSRect rect) { return CGRectGetMaxY(rect); }
static inline CGFloat NSMidX(NSRect rect) { return CGRectGetMidX(rect); }
static inline CGFloat NSMidY(NSRect rect) { return CGRectGetMidY(rect); }
static inline CGFloat NSWidth(NSRect rect) { return CGRectGetWidth(rect); }
static inline CGFloat NSHeight(NSRect rect) { return CGRectGetHeight(rect); }

static inline BOOL NSEqualPoints(NSPoint a, NSPoint b) { return CGPointEqualToPoint(a, b); }
static inline BOOL NSEqualSizes(NSSize a, NSSize b) { return CGSizeEqualToSize(a, b); }
static inline BOOL NSEqualRects(NSRect a, NSRect b) { return CGRectEqualToRect(a, b); }

extern const NSPoint NSZeroPoint;
extern const NSSize NSZeroSize;
extern const NSRect NSZeroRect;
extern const NSEdgeInsets NSEdgeInsetsZero;
