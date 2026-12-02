#include "iso9660.h"
#include <unistd.h> // For usleep
#include <stdlib.h> // malloc, for the DISC BULK READ staging buffer
#include <errno.h>
#include <strings.h> // strcasecmp, strncasecmp (CUE sheets)
#ifdef __WIIU__
#include <libchdr/chd.h> // CHD discs (third_party/libchdr, in the Wii U build)
#include <libchdr/cdrom.h> // CD_FRAME_SIZE
#endif

// This is defined in main.cpp
extern "C" int get_debug_loop();
extern "C" int get_disc_bulk_preset();   // DISC BULK READ, see below
extern "C" int get_toc_fix_preset();     // TOC_FIX (wii/main.cpp), see load_gdi

// TOC_FIX: the single-density area's lead-out = track 2's last FAD + 1, measured
// from its file at load (Flycast gdi.cpp). 13085 is the legacy fixed value.
static u32 gdi_sd_leadout = 13085;

// DISC census counters (defined in ImgReader.cpp). Say which reader is live
// and, when a run is NOT coalesced, which of the five guards rejected it.
extern u32 g_dc_iso, g_dc_runs, g_dc_runsecs;
extern u32 g_dc_fb_small, g_dc_fb_notrk, g_dc_fb_neg, g_dc_fb_short, g_dc_fb_nomem;

bool inbios=true;
FILE* f_1=0;
FILE* f_2=0;



u8 isotemshit[5000];

// Track files open at once (disc_files in wiiu.cfg on the Wii U). A GDI can have
// 99 tracks (Plasma Sword has 66, most of them CD audio), and with every one held
// open the Wii U ran out of files: the BIOS, the flash and the exit's saves then
// failed to open. With a limit, a track's file is opened when the track is read
// and the least recently read one is closed to make room. 0: every track's file
// is opened at load and kept, as before.
#ifdef __WIIU__
int g_disc_files = 8;
#else
int g_disc_files = 0;
#endif

struct file_TrackInfo;
static FILE* iso_file(file_TrackInfo* t);

#ifdef __WIIU__
static bool chd_read_frame(u32 frame, u8* out, u32 bytes, bool swap);
static void chd_close_disc();
#endif
struct file_TrackInfo
{
	FILE* f;        // open now (with a limit, only while it is among the most recently read)
	bool present;   // the track has a file and it opened at load
	u32 used;       // when it was last read, for closing the least recently read
	char path[512];
	u32 FAD;
	u32 SectorSize;
	u32 ctrl;
	s32 offset;
	// CHD discs (load_chd): the track's sectors are frames of the CHD instead of a file (f stays 0, so the read-ahead
	// cache and the bulk reads leave it to this function). chd_frame0 is the frame of sector FAD; audio is swapped.
	bool chd;
	u32 chd_frame0, chd_frames;
	bool chd_swap;

	bool ReadSector(u8 * buff,u32 sector,u32 secsz)
	{
#ifdef __WIIU__
		if (sector>=FAD && chd)
		{
			u8* ptr=isotemshit;
			const u32 rel=sector-FAD;
			if (rel>=chd_frames || !chd_read_frame(chd_frame0+rel,ptr,SectorSize,chd_swap))
				memset(ptr,0,SectorSize);
			ConvertSector(ptr,buff,SectorSize,secsz,sector);
			if (sector==45000)
				PatchRegion_0(buff,secsz);
			if (sector==45006)
				PatchRegion_6(buff,secsz);
			return true;
		}
#endif
		if (sector>=FAD)
		{
			FILE* f=iso_file(this);
			if (SectorSize==0 || f==0)
				printf("Read from missing sector %d\n",sector);
			else
			{
				u8* ptr=isotemshit;
				s32 off2=(sector-FAD)*SectorSize + offset;
				if (off2>=0)
				{
					fseek(f,off2,SEEK_SET);
					fread(ptr,SectorSize,1,f);
				}
				else
				{
					fseek(f,0,SEEK_SET);
					fread(ptr,SectorSize-off2,1,f);
					ptr+=off2;
				}
			//	printf("readed %d bytes from file 0x%X , converting to %d [sec %d]\n",
			//		SectorSize,f,secsz,sector);
				ConvertSector(ptr,buff,SectorSize,secsz,sector);
				if (sector==45000)
					PatchRegion_0(buff,secsz);
				if (sector==45006)
					PatchRegion_6(buff,secsz);
			}
			return true;
		}
		return false;
	}
};

file_TrackInfo iso_tracks[101];
TocInfo gdi_toc;
SessionInfo gdi_ses;
u32 iso_tc=0;
static u32 iso_open_count, iso_use_clock;

// the track's file, opened if needed; with a limit, the least recently read open one is closed first
static FILE* iso_file(file_TrackInfo* t)
{
	if (!t->present)
		return 0;
	t->used=++iso_use_clock;
	if (t->f)
		return t->f;
	if (g_disc_files>0 && iso_open_count>=(u32)g_disc_files)
	{
		file_TrackInfo* lru=0;
		for (u32 i=0;i<iso_tc;i++)
			if (iso_tracks[i].f && &iso_tracks[i]!=t && (!lru || iso_tracks[i].used<lru->used))
				lru=&iso_tracks[i];
		if (lru)
		{
			fclose(lru->f);
			lru->f=0;
			iso_open_count--;
		}
	}
	t->f=fopen(t->path,"rb");
	if (t->f)
		iso_open_count++;
	else
		printf("[disc] can't open %s (errno %d)\n",t->path,errno);
	return t->f;
}

FILE* iso_track_file(int track)
{
	return track>=0 && track<(int)iso_tc ? iso_file(&iso_tracks[track]) : 0;
}

static void iso_close_all()
{
	for (u32 i=0;i<101;i++)
	{
		if (iso_tracks[i].f)
			fclose(iso_tracks[i].f);
		iso_tracks[i].f=0;
		iso_tracks[i].present=false;
	}
	iso_open_count=0;
}

#ifdef __WIIU__
// at exit, once the emulator thread has stopped: every track file is closed before the exit's saves (with dozens
// of tracks open there was no file left for them) and before the app relaunches for the game list
void wiiu_disc_close_files()
{
	u32 n=0;
	for (u32 i=0;i<iso_tc && i<101;i++)
		if (iso_tracks[i].f)
		{
			fclose(iso_tracks[i].f);
			iso_tracks[i].f=0;
			n++;
		}
	printf("[disc] exit: %u track files closed\n",n);
}
#endif

void iso_ReadSSect(u8* p_out,u32 sector,u32 secsz)
{
	for (s32 i=(s32)iso_tc-1;i>=0;i--)
	{
		if (iso_tracks[i].ReadSector(p_out,sector,secsz))
			break;
	}
}

#ifdef __WIIU__
// the read-ahead chunk cache (wiiu/disc_cache_wiiu.cpp)
void wiiu_disc_cache_track(int track, const char *path, u32 ss, s32 offset);
bool wiiu_disc_read(int track, u32 index, u8 *out);

bool wiiu_disc_ready(int track, u32 index, u32 count);

// H1 v2: whether a GD-ROM read of count sectors from StartSector (as iso_DriveReadSector gets it) is in the chunk
// cache; if not, the missing chunks are queued. Tracks the cache doesn't hold say yes (they read as before).
bool wiiu_disc_sectors_ready(u32 StartSector, u32 count)
{
	if (StartSector > 150)
		StartSector -= 150;
	s32 i = (s32)iso_tc - 1;
	while (i >= 0 && iso_tracks[i].FAD > StartSector)
		i--;
	if (i < 0 || !iso_tracks[i].present || !iso_tracks[i].SectorSize)
		return true;
	return wiiu_disc_ready(i, StartSector - iso_tracks[i].FAD, count);
}

static void wiiu_read_sector(u8 *buff, u32 sector, u32 secsz)
{
	// the track as iso_ReadSSect picks it: the last one starting at or before the sector
	s32 i = (s32)iso_tc - 1;
	while (i >= 0 && iso_tracks[i].FAD > sector)
		i--;
	static u8 raw[2352];
	if (i < 0 || !iso_tracks[i].present || !iso_tracks[i].SectorSize ||
	    !wiiu_disc_read(i, sector - iso_tracks[i].FAD, raw))
	{
		iso_ReadSSect(buff, sector, secsz);
		return;
	}
	ConvertSector(raw, buff, iso_tracks[i].SectorSize, secsz, sector);
	if (sector == 45000)
		PatchRegion_0(buff, secsz);
	if (sector == 45006)
		PatchRegion_6(buff, secsz);
}
#endif

void rss(u8* buff,u32 ss,FILE* file)
{
	fseek(file,ss*2352+0x10,SEEK_SET);
	fread(buff,2048,1,file);
}
// ---------------------------------------------------------------------------
// DISC BULK READ (get_disc_bulk_preset).
//
// Found with FRAME_PROF on Street Fighter Alpha 3: the pre-fight load produced
// a 115 ms frame -- five to six dropped frames of visible hitch -- of which
// disc=63.22 ms over rd=68 libGDR_ReadSector() calls, i.e. ~0.9 ms per call.
//
// The cost is not the bytes, it is the round trips. FillReadBuffer()
// (dc/gdrom/gdromv3.cpp) asks for up to 32 sectors at a time, and the loop
// below used to serve that with one fseek and one fread PER SECTOR: 32 trips
// through libfat for what is a single contiguous run of bytes in a single
// file. None of the buffering helps either, because the fseek before each
// read throws away whatever stdio had.
//
// iso_ReadRun() serves the longest run it can in one fseek + one fread and
// then converts out of the staging buffer. The run bound does NOT assume the
// track table is sorted: iso_ReadSSect() scans backwards and takes the first
// entry with FAD <= sector, so sector s belongs to track i exactly when no
// LATER entry also qualifies -- hence the run ends at the smallest FAD above
// StartSector found after i. Anything it declines (single sector, negative
// file offset, short read, missing track) falls through to the original
// per-sector path, which is left untouched so the two agree byte for byte.
// ---------------------------------------------------------------------------
#define ISO_BULK_MAX_SECS 32u    // FillReadBuffer() never asks for more
#define ISO_BULK_MAX_SSZ  2352u  // largest CD sector format

// Lazily allocated (73.5 KB), so the preset costs nothing while it is off.
static u8 *iso_bulk_buf = 0;
static bool iso_bulk_nomem = false;

// Returns how many sectors it served; 0 means "caller, use the slow path".
static u32 iso_ReadRun(u8 *buff, u32 StartSector, u32 SectorCount, u32 secsz)
{
	if (SectorCount < 2)
	{
		g_dc_fb_small++;       // the guest asked for one sector: nothing to coalesce
		return 0;
	}

	// Resolve the track exactly as iso_ReadSSect() would.
	s32 ti = -1;
	for (s32 i = (s32)iso_tc - 1; i >= 0; i--)
		if (iso_tracks[i].FAD <= StartSector) { ti = i; break; }
	if (ti < 0)
	{ g_dc_fb_notrk++; return 0; }

	file_TrackInfo *tr = &iso_tracks[ti];
	if (!tr->present || tr->SectorSize == 0 || tr->SectorSize > ISO_BULK_MAX_SSZ)
	{ g_dc_fb_notrk++; return 0; }

	// The run may not cross into a later track (see the header comment).
	u32 run_end = 0xFFFFFFFFu;
	for (u32 j = (u32)ti + 1; j < iso_tc; j++)
		if (iso_tracks[j].FAD > StartSector && iso_tracks[j].FAD < run_end)
			run_end = iso_tracks[j].FAD;

	u32 run = SectorCount;
	if (run > ISO_BULK_MAX_SECS)                 run = ISO_BULK_MAX_SECS;
	if (run_end != 0xFFFFFFFFu && StartSector + run > run_end)
		run = run_end - StartSector;
	if (run < 2)
	{ g_dc_fb_small++; return 0; }

	s32 off2 = (s32)((StartSector - tr->FAD) * tr->SectorSize) + tr->offset;
	if (off2 < 0)
	{ g_dc_fb_neg++; return 0; }   // pre-start offset: slow path handles it

	if (iso_bulk_buf == 0)
	{
		if (iso_bulk_nomem)
			return 0;
		iso_bulk_buf = (u8*)malloc(ISO_BULK_MAX_SECS * ISO_BULK_MAX_SSZ);
		if (iso_bulk_buf == 0) { iso_bulk_nomem = true; g_dc_fb_nomem++; return 0; }
	}

	FILE *tf = iso_file(tr);
	if (tf == 0)
	{ g_dc_fb_notrk++; return 0; }
	fseek(tf, off2, SEEK_SET);
	if (fread(iso_bulk_buf, tr->SectorSize, run, tf) != run)
	{ g_dc_fb_short++; return 0; }  // short read: slow path behaves as before

	for (u32 k = 0; k < run; k++)
	{
		u8 *src = iso_bulk_buf + (size_t)k * tr->SectorSize;
		u32 sec = StartSector + k;
		ConvertSector(src, buff, tr->SectorSize, secsz, sec);
		if (sec == 45000) PatchRegion_0(buff, secsz);
		if (sec == 45006) PatchRegion_6(buff, secsz);
		buff += secsz;
	}
	g_dc_runs++;
	g_dc_runsecs += run;
	return run;
}

void iso_DriveReadSector(u8 * buff,u32 StartSector,u32 SectorCount,u32 secsz)
{

  // DOLPHIN ERROR LOOP
	g_dc_iso++;   // census: proves the ISO reader is the live one

  if(get_debug_loop() == 1){
	  printf("GDR(ISO)->Read : Sector %d , size %d , mode %d \n",StartSector,SectorCount,secsz);
  }
	if (StartSector>150)
		StartSector-=150;
#ifdef __WIIU__
	for (; SectorCount; SectorCount--, StartSector++, buff += secsz)
		wiiu_read_sector(buff, StartSector, secsz);
	return;
#endif
	while(SectorCount)
	{
		u32 got = get_disc_bulk_preset()
				  ? iso_ReadRun(buff, StartSector, SectorCount, secsz) : 0;
		if (got == 0)
		{
			iso_ReadSSect(buff,StartSector,secsz);
			got = 1;
		}
		buff        += secsz * got;
		StartSector += got;
		SectorCount -= got;
	}
	return;
}
/*
void iso_GetSessionsInfo(SessionInfo* sessions)
{
	printf("iso_GetSessionsInfo\n");
}
void iso_DriveGetTocInfo(TocInfo* toc,DiskArea area)
{
	printf("GDROM toc\n");
	memset(toc,0,sizeof(TocInfo));
}
*/
void iso_DriveGetTocInfo(TocInfo* toc,DiskArea area)
{
	memcpy(toc,&gdi_toc,sizeof(TocInfo));
	if(area==SingleDensity)
	{
		toc->LeadOut.FAD=get_toc_fix_preset() ? gdi_sd_leadout : 13085;
		toc->FistTrack=1;
		toc->LastTrack=2;

		for (int tr=2;tr<99;tr++)
		{
			toc->tracks[tr].FAD=0xFFFFFFF;
			toc->tracks[tr].Addr=0xFF;
			toc->tracks[tr].Control=0xFF;
		}
	}
	else
	{
		toc->LeadOut.FAD=549300;
		toc->FistTrack=3;
		toc->LastTrack=gdi_toc.LastTrack;

		for (int tr=0;tr<2;tr++)
		{
			toc->tracks[tr].FAD=0xFFFFFFF;
			toc->tracks[tr].Addr=0xFF;
			toc->tracks[tr].Control=0xFF;
		}
	}
}
void iso_GetSessionsInfo(SessionInfo* sessions)
{
	memcpy(sessions,&gdi_ses,sizeof(SessionInfo));
}
//TODO : fix up
u32 iso_DriveGetDiscType()
{
	if (iso_tc==0)
		return NoDisk;
	else
		return GdRom;
}

static int iso_add_track(u32 i, const char* path, u32 FADS, u32 CTRL, u32 SSIZE, s32 OFFSET);
static bool iso_finish_toc();

bool load_gdi(char* file_)
{
	char file[512];
	strcpy(file,file_);
	iso_close_all();   // a disc swap: the old disc's files
	memset(&gdi_toc,0xFFFFFFFF,sizeof(gdi_toc));
	memset(&gdi_ses,0xFFFFFFFF,sizeof(gdi_ses));
	FILE* t=fopen(file,"rb");
	if (!t)
		return false;
	
	iso_tc=0;

	fscanf(t,"%d\r\n",&iso_tc);
	if (iso_tc==0 || iso_tc>99)
		return false;

	printf("\nGDI : %d tracks\n",iso_tc);

	char temp[512];
	char path[512];
	strcpy(path,file);
	size_t len=strlen(file);
	while (len>2)
	{
		if (path[len]=='/' || path[len]=='\\')
			break;
		len--;
	}
	len++;
	char* pathptr=&path[len];
	u32 TRACK=0,FADS=0,CTRL=0,SSIZE=0;
	s32 OFFSET=0;
	u32 with_file=0,found=0;
	for (u32 i=0;i<iso_tc;i++)
	{

		//TRACK FADS CTRL SSIZE file OFFSET

		// the file name may be quoted (Redump dumps: "Name (Track 1).bin"), which %s can't read
		fscanf(t,"%d %d %d %d ",&TRACK,&FADS,&CTRL,&SSIZE);
		int c=fgetc(t);
		size_t n=0;
		if (c=='"')
		{
			while ((c=fgetc(t))!=EOF && c!='"' && n<sizeof(temp)-1)
				temp[n++]=(char)c;
		}
		else
		{
			while (c!=EOF && c!=' ' && c!='\t' && c!='\r' && c!='\n' && n<sizeof(temp)-1)
			{
				temp[n++]=(char)c;
				c=fgetc(t);
			}
		}
		temp[n]=0;
		fscanf(t,"%d\r\n",&OFFSET);
		printf("file %s[%d] : FAD:%d,CTRL : %d, SSIZE :%d,OFFSET:%d\n",temp,TRACK,FADS,CTRL,SSIZE,OFFSET);

		strcpy(pathptr,temp);
		const int st=iso_add_track(i,path,FADS,CTRL,SSIZE,OFFSET);
		with_file+=st>=0;
		found+=st>0;
	}

	if (g_disc_files>0)
		printf("GDI : %u of %u track files found; opened when read, up to %d at a time (disc_files)\n",found,with_file,g_disc_files);
	else
		printf("GDI : %u of %u track files open, all kept open (disc_files=0)\n",found,with_file);
	return iso_finish_toc();
}

// One track of the table: its file (path; null when the sectors come from elsewhere, a CHD), first sector (FADS,
// from the disc's start), CTRL (4 data, 0 audio), sector size and the byte offset in the file where sector FADS starts.
// Returns -1 for a track with no file (SSIZE 0 or no path), 0 if its file is missing, 1 if found.
static int iso_add_track(u32 i, const char* path, u32 FADS, u32 CTRL, u32 SSIZE, s32 OFFSET)
{
	iso_tracks[i].f=0;
	iso_tracks[i].present=false;
	iso_tracks[i].path[0]=0;
	int st=-1;
	if (SSIZE!=0 && path)
	{
		snprintf(iso_tracks[i].path,sizeof(iso_tracks[i].path),"%s",path);
		st=0;
		FILE* tf=fopen(path,"rb");
		if (tf)
		{
			st=1;
			iso_tracks[i].present=true;
			if (g_disc_files>0)
				fclose(tf);   // opened again when the track is read
			else
			{
				iso_tracks[i].f=tf;
				iso_open_count++;
			}
		}
		else
			printf("[disc] track %u: can't open %s (errno %d)\n",i+1,path,errno);
#ifdef __WIIU__
		if (iso_tracks[i].present)
			wiiu_disc_cache_track(i, path, SSIZE, OFFSET);
#endif
	}

	iso_tracks[i].FAD=FADS;
	iso_tracks[i].offset=OFFSET;
	iso_tracks[i].SectorSize=SSIZE;
	iso_tracks[i].ctrl=CTRL;
	iso_tracks[i].chd=false;

	gdi_toc.tracks[i].Addr=0;
	gdi_toc.tracks[i].Control=CTRL;
	gdi_toc.tracks[i].FAD=FADS+150;
	return st;
}

// The TOC and sessions once iso_tc tracks are in (GDI and CUE alike)
static bool iso_finish_toc()
{
	gdi_toc.LastTrack=iso_tc;

	// TOC_FIX (Flycast gdi.cpp): track 2's end from its file size, for the
	// single-density lead-out. Measured whatever the preset; only read with it on.
	gdi_sd_leadout = 13085;
	FILE *t2 = iso_tc >= 2 && iso_tracks[1].SectorSize ? iso_file(&iso_tracks[1]) : 0;
	if (t2)
	{
		fseek(t2, 0, SEEK_END);
		const long fsz = ftell(t2);
		if (fsz > (long)iso_tracks[1].offset)
			gdi_sd_leadout = gdi_toc.tracks[1].FAD +
			                 (u32)(fsz - iso_tracks[1].offset) / iso_tracks[1].SectorSize;
		printf("GDI : single-density lead-out %u (legacy 13085)\n", gdi_sd_leadout);
	}

	const bool toc_fix = get_toc_fix_preset() != 0;

	gdi_ses.SessionCount=2;
	//session 1 : start @ track 1, and its fad
	gdi_ses.SessionStart[0]=1;
	gdi_ses.SessionFAD[0]=gdi_toc.tracks[0].FAD;


	//session 2 : start @ track 3, and its fad
	// TOC_FIX: this line wrote [0] -- session 1 then started at track 3 and
	// session 2 kept the 0xFF fill. Flycast: 1 and 3.
	gdi_ses.SessionStart[toc_fix ? 1 : 0]=3;
	gdi_ses.SessionFAD[1]=gdi_toc.tracks[2].FAD;
	gdi_ses.SessionsEndFAD=549300;

	return true;
}
// CUE sheet (CDRWIN format), as Redump dumps GD-ROMs: one BINARY file per track, "REM SINGLE-DENSITY AREA" before
// tracks 1-2 and "REM HIGH-DENSITY AREA" before track 3, which starts the high-density area at sector 45000.
// A FILE starts at the current disc position; a TRACK's INDEX 01 (mm:ss:ff from the start of its FILE, 75 frames a
// second) is where the track begins, and anything before it in the file (INDEX 00, the pregap) is skipped with the
// track's byte offset. PREGAP adds sectors that no file holds. The file's whole length moves the position on.
// A sheet that fails partway: close the track files opened so far
static bool iso_drop_tracks()
{
	iso_close_all();
	iso_tc=0;
	return false;
}
static u32 cue_msf(const char* s)
{
	unsigned m=0,sec=0,fr=0;
	if (sscanf(s,"%u:%u:%u",&m,&sec,&fr)!=3)
		return 0;
	return (m*60+sec)*75+fr;
}
static bool load_cue(char* file_)
{
	char file[512];
	strncpy(file,file_,sizeof(file)-1);
	file[sizeof(file)-1]=0;
	iso_close_all();   // a disc swap: the old disc's files
	memset(&gdi_toc,0xFFFFFFFF,sizeof(gdi_toc));
	memset(&gdi_ses,0xFFFFFFFF,sizeof(gdi_ses));
	FILE* t=fopen(file,"rb");
	if (!t)
		return false;

	char dir[512];
	strcpy(dir,file);
	char* slash=strrchr(dir,'/');
	if (!slash) slash=strrchr(dir,'\\');
	char* name_at=slash ? slash+1 : dir;

	char path[512]="";        // the current FILE
	long file_size=0;
	u32 pos=0;                // disc sector where the current FILE starts
	bool have_file=false, high_density=false;
	u32 track_ssize=0, track_ctrl=0, pregap=0;
	bool track_open=false;
	iso_tc=0;

	char line[600];
	while (fgets(line,sizeof(line),t))
	{
		char* p=line;
		while (*p==' ' || *p=='\t') p++;
		char* e=p+strlen(p);
		while (e>p && (e[-1]=='\r' || e[-1]=='\n' || e[-1]==' ' || e[-1]=='\t')) *--e=0;

		if (!strncasecmp(p,"REM ",4))
		{
			if (strstr(p,"HIGH-DENSITY"))
			{
				if (have_file) { pos+=file_size/2352; have_file=false; }   // a FILE before the area ends here
				pos=45000;
				high_density=true;
			}
		}
		else if (!strncasecmp(p,"FILE ",5))
		{
			if (have_file && track_ssize)
				pos+=(u32)(file_size/track_ssize);   // the previous FILE's sectors
			char* q1=strchr(p,'"');
			char* q2=q1 ? strchr(q1+1,'"') : nullptr;
			if (!q1 || !q2 || (size_t)(q2-q1-1)>=sizeof(path)-(name_at-dir))
				{ fclose(t); return iso_drop_tracks(); }
			strcpy(path,dir);
			memcpy(path+(name_at-dir),q1+1,q2-q1-1);
			path[(name_at-dir)+(q2-q1-1)]=0;
			if (strncasecmp(q2+1," BINARY",7))
				{ printf("CUE : only BINARY files (%s)\n",p); fclose(t); return iso_drop_tracks(); }
			FILE* f=fopen(path,"rb");
			if (!f)
				{ printf("CUE : missing %s\n",path); fclose(t); return iso_drop_tracks(); }
			fseek(f,0,SEEK_END);
			file_size=ftell(f);
			fclose(f);
			have_file=true;
			track_open=false;
		}
		else if (!strncasecmp(p,"TRACK ",6))
		{
			if (!have_file || iso_tc>=99)
				{ fclose(t); return iso_drop_tracks(); }
			const char* mode=strchr(p+6,' ');
			while (mode && *mode==' ') mode++;
			if (!mode)
				{ fclose(t); return iso_drop_tracks(); }
			if (!strcasecmp(mode,"AUDIO"))                                   { track_ssize=2352; track_ctrl=0; }
			else if (!strcasecmp(mode,"MODE1/2352") || !strcasecmp(mode,"MODE2/2352")) { track_ssize=2352; track_ctrl=4; }
			else if (!strcasecmp(mode,"MODE1/2048"))                         { track_ssize=2048; track_ctrl=4; }
			else
				{ printf("CUE : track mode %s not supported\n",mode); fclose(t); return iso_drop_tracks(); }
			track_open=true;
			pregap=0;
		}
		else if (!strncasecmp(p,"PREGAP ",7))
		{
			pregap=cue_msf(p+7);
		}
		else if (!strncasecmp(p,"INDEX ",6) && track_open)
		{
			unsigned idx=0;
			char msf[16]="";
			if (sscanf(p+6,"%u %15s",&idx,msf)!=2 || idx!=1)
				continue;   // INDEX 00 (pregap start) and sub-indexes don't move the track
			const u32 at=cue_msf(msf);
			pos+=pregap;   // silence before the track that the file doesn't hold
			const u32 fads=pos+at;
			const s32 offset=(s32)(at*track_ssize);
			printf("CUE : track %u at %u, %s, sector %u bytes, offset %d: %s\n",iso_tc+1,fads,
			       track_ctrl ? "data" : "audio",track_ssize,offset,path+(name_at-dir));
			iso_add_track(iso_tc,path,fads,track_ctrl,track_ssize,offset);
			iso_tc++;
			track_open=false;
		}
	}
	fclose(t);

	// the iso reader is the GD-ROM's: tracks 1-2 single density, track 3 starting the high-density area
	if (!high_density || iso_tc<3 || iso_tracks[2].FAD!=45000)
	{
		printf("CUE : not a GD-ROM layout (%u tracks, high density %d)\n",iso_tc,(int)high_density);
		return iso_drop_tracks();
	}
	printf("\nCUE : %u tracks\n",iso_tc);
	return iso_finish_toc();
}

#ifdef __WIIU__
// CHD (MAME's compressed hunks of data, read with libchdr). A CD/GD CHD stores the disc as frames of 2352 data bytes
// plus 96 subcode bytes, a whole number of frames per hunk, the tracks one after another, each track's frames rounded
// up to a multiple of 4 in storage. In GD-ROM metadata (CHGD tags, as chdman writes them) a track's FRAMES is the
// whole span it covers in the disc's numbering, up to the next track, so the tracks' first sectors are the running sum
// of FRAMES: track 2's span reaches 45000, where track 3 starts the high-density area. PAD is the filler at the end
// of that span; it is stored like the rest. A pregap marked as stored (PGTYPE starting with V) sits before the track's
// first sector. Older CHDs whose track 3 doesn't land on 45000 by that sum get it put there.
// CD audio is stored big-endian in a CHD; the reader returns it little-endian, as a .bin holds it.
// Checked against Redump .bin files (chdman 0.251 createcd from the .cue): every track's sectors identical.
static chd_file* chd_disc=nullptr;
static u8* chd_hunk=nullptr;
static u32 chd_hunk_bytes=0, chd_hunk_frames=0, chd_hunk_cached=0xFFFFFFFF;

static bool chd_read_frame(u32 frame, u8* out, u32 bytes, bool swap)
{
	if (!chd_disc || !chd_hunk_frames)
		return false;
	const u32 hunk=frame/chd_hunk_frames;
	if (hunk!=chd_hunk_cached)
	{
		if (chd_read(chd_disc,hunk,chd_hunk)!=CHDERR_NONE)
		{
			chd_hunk_cached=0xFFFFFFFF;
			return false;
		}
		chd_hunk_cached=hunk;
	}
	const u8* src=chd_hunk+(frame%chd_hunk_frames)*CD_FRAME_SIZE;
	if (swap)
	{
		for (u32 i=0;i+1<bytes;i+=2)
		{
			out[i]=src[i+1];
			out[i+1]=src[i];
		}
	}
	else
		memcpy(out,src,bytes);
	return true;
}

static void chd_close_disc()
{
	if (chd_disc)
		chd_close(chd_disc);
	chd_disc=nullptr;
	free(chd_hunk);
	chd_hunk=nullptr;
	chd_hunk_cached=0xFFFFFFFF;
}

static bool load_chd(char* file)
{
	chd_close_disc();
	iso_close_all();   // a disc swap: the old disc's files
	memset(&gdi_toc,0xFFFFFFFF,sizeof(gdi_toc));
	memset(&gdi_ses,0xFFFFFFFF,sizeof(gdi_ses));
	chd_error err=chd_open(file,CHD_OPEN_READ,nullptr,&chd_disc);
	if (err!=CHDERR_NONE)
	{
		printf("CHD : %s: %s\n",file,chd_error_string(err));
		chd_disc=nullptr;
		return false;
	}
	const chd_header* h=chd_get_header(chd_disc);
	chd_hunk_bytes=h->hunkbytes;
	chd_hunk_frames=chd_hunk_bytes/CD_FRAME_SIZE;
	if (!chd_hunk_frames || chd_hunk_frames*CD_FRAME_SIZE!=chd_hunk_bytes || !(chd_hunk=(u8*)malloc(chd_hunk_bytes)))
	{
		printf("CHD : not a CD image (hunk %u bytes)\n",chd_hunk_bytes);
		chd_close_disc();
		return false;
	}

	u32 frame=0;     // CHD frame where the next track's stored data starts
	u32 sector=0;    // disc sector where the next track's span starts
	iso_tc=0;
	for (u32 idx=0;idx<99;idx++)
	{
		char meta[256];
		u32 len=0;
		if (chd_get_metadata(chd_disc,GDROM_TRACK_METADATA_TAG,idx,meta,sizeof(meta)-1,&len,nullptr,nullptr)!=CHDERR_NONE)
			break;
		meta[len<sizeof(meta) ? len : sizeof(meta)-1]=0;
		int tn=0,frames=0,pad=0,pregap=0,postgap=0;
		char type[32]="",sub[32]="",pgtype[32]="",pgsub[32]="";
		if (sscanf(meta,GDROM_TRACK_METADATA_FORMAT,&tn,type,sub,&frames,&pad,&pregap,pgtype,pgsub,&postgap)!=9 ||
		    tn!=(int)iso_tc+1 || frames<=0 || pregap<0 || pregap>frames || postgap<0)
		{
			printf("CHD : bad track metadata '%s'\n",meta);
			chd_close_disc();
			iso_tc=0;
			return false;
		}
		u32 ssize,ctrl;
		if (!strcmp(type,"AUDIO"))                                     { ssize=2352; ctrl=0; }
		else if (!strcmp(type,"MODE1_RAW") || !strcmp(type,"MODE2_RAW")) { ssize=2352; ctrl=4; }
		else if (!strcmp(type,"MODE1"))                                 { ssize=2048; ctrl=4; }
		else if (!strcmp(type,"MODE2"))                                 { ssize=2336; ctrl=4; }
		else
		{
			printf("CHD : track %d type %s not supported\n",tn,type);
			chd_close_disc();
			iso_tc=0;
			return false;
		}
		if (tn==3 && sector!=45000)
			sector=45000;   // the high-density area, for CHDs whose track 2 span doesn't reach it
		const u32 stored_pg=pgtype[0]=='V' ? (u32)pregap : 0;
		const u32 lba=sector+(u32)pregap;
		iso_add_track(iso_tc,nullptr,lba,ctrl,ssize,0);
		file_TrackInfo& t=iso_tracks[iso_tc];
		t.chd=true;
		t.chd_frame0=frame+stored_pg;
		t.chd_frames=(u32)frames-stored_pg;
		t.chd_swap=ctrl==0;
		printf("CHD : track %d at %u, %s, %u frames from frame %u\n",tn,lba,type,t.chd_frames,t.chd_frame0);
		iso_tc++;
		frame+=(u32)frames+((4-(u32)frames%4)%4);
		sector+=(u32)frames+((u32)pregap-stored_pg)+(u32)postgap;
	}
	if (iso_tc<3 || iso_tracks[2].FAD!=45000)
	{
		printf("CHD : not a GD-ROM (%u GD tracks)\n",iso_tc);
		chd_close_disc();
		iso_tc=0;
		return false;
	}
	printf("\nCHD : %u tracks, %u frames a hunk\n",iso_tc,chd_hunk_frames);
	const bool ok=iso_finish_toc();
	gdi_sd_leadout=gdi_toc.tracks[1].FAD+iso_tracks[1].chd_frames;   // track 2's end, as the GDI path measures it
	return ok;
}
#endif

bool iso_init(char* file)
{
	size_t len=strlen(file);
	if (len>4)
	{
		if (strcmp( &file[len-4],".gdi")==0)    //stricmp on *nix is?
		{
			return load_gdi(file);
		}
		if (strcasecmp(&file[len-4],".cue")==0)
			return load_cue(file);
#ifdef __WIIU__
		if (strcasecmp(&file[len-4],".chd")==0)
			return load_chd(file);
#endif
	}
	return false;
}

void iso_term()
{
	iso_close_all();
#ifdef __WIIU__
	chd_close_disc();
#endif
}

