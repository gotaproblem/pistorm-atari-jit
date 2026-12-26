/*
 * ps3d_list.h - one frame of a PS3D program, as the 68k writes it.
 *
 * The program (Crowd Runner, PSCROWD) keeps its game; each frame it writes
 * this list into its own memory and hands it to the PS3D NatFeat, and the
 * ps3d renderer (a process of its own, on the Pi's GPU) draws it.
 *
 * All values big-endian, as the 68k writes them. Positions are in the
 * game's world units: x across (0 the track's middle), y up (0 the
 * track's surface), z along it, away from the camera. Colours 0x00RRGGBB.
 *
 *   header   'P3DL', u16 version, u16 records, u32 bytes (all of it)
 *   records  u16 type, u16 bytes (this record, header included, a
 *            multiple of 4), then the record's fields
 *
 * A renderer skips a record it does not know by its length, so new kinds
 * can be added without breaking an older one.
 *
 * This file is shared word for word by pistorm-atari-jit (ps3d/) and the
 * game (crowdrunner-apjos/src/).
 */
#ifndef PS3D_LIST_H
#define PS3D_LIST_H

#define PS3D_MAGIC      0x5033444CUL    /* 'P3DL' */
#define PS3D_VERSION    1
#define PS3D_LIST_MAX   (512L * 1024)   /* the largest list a frame may send */

enum ps3d_rec
{
	/* the view: s32 camx, camy, camz (the eye); s32 f (focal length,
	 * pixels); s16 cx, hor (the screen point straight ahead); s16 w, h
	 * (the frame); s32 znear, zfar */
	P3_CAMERA = 1,

	/* the world: u16 element (0 air, 1 water, 2 earth, 3 fire); u16 flags;
	 * u32 sky_top, haze, void (colours); s32 t (steps), dist, dist_l,
	 * dist_r (the scrolls: the middle, the +1 belt, the +49 belt); s16 tw
	 * (half the track), gw (a belt), seam, slab, rail, endz; s32 fogz (the
	 * haze is full there) */
	P3_SCENE = 2,

	/* a solid box: s32 x0 y0 z0 x1 y1 z1; u16 front texture, side
	 * texture (P3T_*, 0 none: flat colour); u32 front tint, side tint;
	 * u16 flags (P3B_*), u16 spare */
	P3_BOX = 3,

	/* a figure: u16 model (P3M_*), u16 anim (P3A_*); s32 x y z (its
	 * feet); s32 height (world units); s16 phase (0..255 through its
	 * cycle), s16 facing (degrees, 0 = away from the camera, towards the
	 * enemy; 180 = towards the camera); u32 tint; u16 flash (0..255 white),
	 * u16 squash (256 = full height); s16 param (anim's own: a stomp's
	 * raise 0..256, a fall's steps), s16 look (which giant; the squad's
	 * tier: 0 the archer, 1 knight, 2 champion, 3 hero) */
	P3_FIG = 4,

	/* a flat picture standing upright facing the camera: u16 texture,
	 * u16 flags (P3S_*); s32 x y z (bottom middle); s32 w h; u32 tint
	 * (multiplies), u16 alpha (0..256), u16 frame (of a sheet, 0 the
	 * first) */
	P3_SPRITE = 5,

	/* a 2D rectangle over everything, screen pixels: s16 x y w h; u32
	 * colour; u16 alpha (0..256), u16 spare. The HUD's text arrives as
	 * these, exactly as the game draws it. */
	P3_RECT2D = 6,

	/* text standing in the world (gate and wall numbers): s32 x y z
	 * (bottom middle); s32 height; u32 colour, outline; u16 chars,
	 * u16 spare; then the chars (A-Z 0-9 + - * / . : ! _), padded to 4 */
	P3_TEXT3D = 7
};

/* textures in CROWD3D.PAK: their numbers */
enum ps3d_tex
{
	P3T_NONE = 0,
	P3T_ROAD, P3T_EDGE, P3T_BELT,
	P3T_WATER, P3T_CLOUDS, P3T_EARTH, P3T_LAVA,
	P3T_GATE, P3T_PORTAL,
	P3T_WALL0, P3T_WALL1, P3T_WALL2, P3T_WALL3, P3T_WALL4,
	P3T_CASTLE, P3T_SKYCASTLE,
	P3T_ARROW,
	P3T_HILLS_AIR, P3T_HILLS_WATER, P3T_HILLS_EARTH, P3T_HILLS_FIRE,
	P3T_SOLDIER, P3T_KNIGHT,
	/* the painted set (art/3d/): sheets are one texture, their frames side
	 * by side in equal cells, standing on the cells' bottom edge */
	P3T_SQ_WALK, P3T_SQ_SHOOT,      /* the squad from behind: 8, 4 frames */
	P3T_ARROW2, P3T_PORTAL2,
	P3T_WALLD,                      /* the wall, 5 frames: whole to rubble */
	P3T_BALUSTRADE, P3T_ROAD2, P3T_BELT2, P3T_KERB2,
	P3T_FONT,                       /* the gates' numbers: 0-9 + - x / */
	P3T_EL,                         /* each element's own (P3E_*) from here */
	/* the squad's tiers (P3_FIG P3M_SOLDIER, look 1..3), after the 4
	 * elements of P3E_N: walk 8 frames, shoot 6 (stand, nock, draw, full
	 * draw, loose, follow through), cheer 6 */
	P3T_KN_WALK = P3T_EL + 4 * 12, P3T_KN_SHOOT, P3T_KN_CHEER,
	P3T_CH_WALK, P3T_CH_SHOOT, P3T_CH_CHEER,
	P3T_HE_WALK, P3T_HE_SHOOT, P3T_HE_CHEER,
	P3T_ARROWK,                     /* the knights' and champions' arrow */
	P3T_ARROWH,                     /* the hero's, with its trail */
	P3T_BURST,                      /* light, 4 frames: a hero arrow's hit */
	P3T_COLUMN,                     /* light, 8 frames: a change of tier */
	P3T_CRACKS,                     /* 4 frames, more each: a +1 gate shot at */
	P3T_GATE1, P3T_GATE2, P3T_GATE3,  /* a box face: the gate cracked, stages
	                                   * 1..3 (the scene's P3T_GATED frames) */
	P3T_GATED,                      /* each scene's (4) gate breaking, 6
	                                 * frames: whole, 3 cracked, bursting, rubble */
	P3T_N = P3T_GATED + 4
};

/* an element's own pictures: P3T_EL + element * P3E_N + one of these */
enum ps3d_el_tex
{
	P3E_GROUND = 0, P3E_HORIZON, P3E_CASTLE, P3E_GATE,
	P3E_ENEMY,                      /* 8 frames walking at us */
	P3E_GWALK, P3E_GSTOMP, P3E_GFALL,       /* the giant, 4 frames each */
	P3E_OBST1, P3E_OBST2,
	P3E_ROAD,                       /* the track's paving (the middle path, the
	                                   aprons), in place of the common one */
	P3E_BALUS,                      /* the balustrade along the edges, front on */
	P3E_N
};

/* models */
enum ps3d_model
{
	P3M_SOLDIER = 0,        /* the squad's archer */
	P3M_KNIGHT,             /* the swarm */
	P3M_GIANT,              /* a giant (look: which) */
	P3M_N
};

/* animations */
enum ps3d_anim
{
	P3A_STAND = 0,          /* still, bow up: shooting */
	P3A_WALK,               /* phase through the stride */
	P3A_RUN,
	P3A_STOMP,              /* a giant: param = the boot's raise, 0..256 */
	P3A_FALL,               /* param = steps since it fell */
	P3A_CHEER               /* the squad at a level's end: phase through it */
};

/* P3_BOX flags */
#define P3B_NOTOP       0x0001  /* no lid (a gate's frame is open on top) */
#define P3B_GLOW        0x0002  /* the textured face unlit: a sign, a portal */
#define P3B_FACE_RIGHT  0x0004  /* the textured face is the +x side, not the
                                 * one facing the camera (the portal) */

/* P3_SPRITE flags */
#define P3S_SKY         0x0001  /* on the horizon, behind everything */
#define P3S_ADD         0x0002  /* added, not covering: sparks, glow */
#define P3S_FLAT        0x0004  /* lying on the ground, not standing */

/* reading it, either end */
#define P3_GET16(p)     ((unsigned)(((const unsigned char *)(p))[0] << 8 | \
                                    ((const unsigned char *)(p))[1]))
#define P3_GET32(p)     ((unsigned long)P3_GET16(p) << 16 | P3_GET16((const unsigned char *)(p) + 2))

#endif /* PS3D_LIST_H */
