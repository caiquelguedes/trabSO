/*
*  myfs.c - Implementacao do sistema de arquivos MyFS
* nomes: Alexya Vitoria de Jesus Silva - 202265002AB
*		Caíque Luiz Guedes Honório de Paula - 202376026
*		Igor da Silva Amorim - 202265140AB
*
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "myfs.h"
#include "vfs.h"
#include "inode.h"
#include "util.h"

#define MYFS_MAGIC            0x3153464Du
#define MYFS_VERSION          1u
#define MYFS_FSID             1
#define MYFS_SUPERBLOCK_SECTOR 0u
#define MYFS_INODE_SECTORS    64u

// Entrada de diretorio: nome (256 bytes) + numero do i-node
#define MYFS_DIRNAME_SIZE     256u
#define MYFS_DIRENTRY_SIZE    (MYFS_DIRNAME_SIZE + sizeof (unsigned int))

typedef struct {
	unsigned int magic;
	unsigned int version;
	unsigned int blockSize;
	unsigned int sectorsPerBlock;
	unsigned int firstDataSector;
	unsigned int numDataBlocks;
	unsigned int bitmapStartSector;
	unsigned int bitmapNumSectors;
	unsigned int rootInode;
} MyFSSuperblock;

#define MYFS_SB_FIELDS 9

// O descritor guarda so o numero do i-node; o i-node e relido a cada operacao
typedef struct {
	int status;
	int type;
	Disk *d;
	unsigned int inumber;
	unsigned int pos;
} MyFSDesc;

static MyFSDesc myFSDesc[MAX_FDS];
static int myFSMounted = 0;
static Disk *myFSDisk = NULL;
static MyFSSuperblock myFSsb;
static unsigned char *myFSBitmap = NULL;

static void myFSZeroSector (Disk *d, unsigned long sector);
static int myFSInitInodeArea (Disk *d);
static int myFSSuperblockRead (Disk *d, MyFSSuperblock *sb);
static int myFSSuperblockWrite (Disk *d, const MyFSSuperblock *sb);
static int myFSBitmapSectorSave (unsigned int n);
static unsigned int myFSBlockAlloc (void);
static void myFSBlockFree (unsigned int blockAddr);
static unsigned int myFSMaxInode (void);

static MyFSDesc *myFSGetDesc (int fd);
static int myFSNewDesc (Disk *d, unsigned int inumber, int type);
static void myFSFreeDesc (MyFSDesc *desc);

static unsigned int myFSNumBlocks (Inode *i);
static int myFSExtensionAvailable (Disk *d, Inode *i, unsigned int numBlocks);

static int myFSBlockReadPartial (Disk *d, unsigned int base, unsigned int off,
                                 unsigned char *buf, unsigned int len);
static int myFSBlockWritePartial (Disk *d, unsigned int base, unsigned int off,
                                  const unsigned char *buf, unsigned int len);
static int myFSReadBytes (Disk *d, Inode *i, unsigned int offset,
                          unsigned char *buf, unsigned int len);
static int myFSWriteBytes (Disk *d, Inode *i, unsigned int offset,
                           const unsigned char *buf, unsigned int len);

static unsigned int myFSFreeInodeNumber (Disk *d);
static Inode *myFSCreateInode (Disk *d, unsigned int type);
static int myFSDirFind (Disk *d, Inode *dir, const char *name,
                        unsigned int *inodeNumber, unsigned int *index);
static int myFSDirAdd (Disk *d, Inode *dir, const char *name,
                       unsigned int inodeNumber);
static int myFSDirRemove (Disk *d, Inode *dir, const char *name,
                          unsigned int *inodeNumber);
static void myFSPathNormalize (const char *path, char *out, size_t outSize);
static int myFSFileName (const char *path, char *name, size_t nameSize);
static int myFSInodeIsOpen (Disk *d, unsigned int number);
static void myFSFreeInodeTree (Inode *i);

static void myFSZeroSector (Disk *d, unsigned long sector) {
	unsigned char zeros[DISK_SECTORDATASIZE];
	memset (zeros, 0, sizeof (zeros));
	diskWriteSector (d, sector, zeros);
}

// Grava cada i-node com o seu numero (o disco novo vem cheio de espacos)
static int myFSInitInodeArea (Disk *d) {
	for (unsigned int n = 1; n <= myFSMaxInode(); n++) {
		Inode *i = inodeCreate (n, d);
		if (!i) return -1;
		free (i);
	}
	return 0;
}

static int myFSSuperblockRead (Disk *d, MyFSSuperblock *sb) {
	unsigned char sector[DISK_SECTORDATASIZE];
	unsigned int fields[MYFS_SB_FIELDS];

	if (diskReadSector (d, MYFS_SUPERBLOCK_SECTOR, sector) < 0) return -1;
	for (int i = 0; i < MYFS_SB_FIELDS; i++)
		char2ul (&sector[i * sizeof (unsigned int)], &fields[i]);

	sb->magic             = fields[0];
	sb->version           = fields[1];
	sb->blockSize         = fields[2];
	sb->sectorsPerBlock   = fields[3];
	sb->firstDataSector   = fields[4];
	sb->numDataBlocks     = fields[5];
	sb->bitmapStartSector = fields[6];
	sb->bitmapNumSectors  = fields[7];
	sb->rootInode         = fields[8];
	return 0;
}

static int myFSSuperblockWrite (Disk *d, const MyFSSuperblock *sb) {
	unsigned char sector[DISK_SECTORDATASIZE];
	unsigned int fields[MYFS_SB_FIELDS];

	fields[0] = sb->magic;
	fields[1] = sb->version;
	fields[2] = sb->blockSize;
	fields[3] = sb->sectorsPerBlock;
	fields[4] = sb->firstDataSector;
	fields[5] = sb->numDataBlocks;
	fields[6] = sb->bitmapStartSector;
	fields[7] = sb->bitmapNumSectors;
	fields[8] = sb->rootInode;

	memset (sector, 0, sizeof (sector));
	for (int i = 0; i < MYFS_SB_FIELDS; i++)
		ul2char (fields[i], &sector[i * sizeof (unsigned int)]);
	return diskWriteSector (d, MYFS_SUPERBLOCK_SECTOR, sector);
}

static int myFSBitmapSectorSave (unsigned int n) {
	if (!myFSDisk || !myFSBitmap || n >= myFSsb.bitmapNumSectors) return -1;
	return diskWriteSector (myFSDisk,
	                        myFSsb.bitmapStartSector + n,
	                        &myFSBitmap[n * DISK_SECTORDATASIZE]);
}

// Bit 1 = bloco ocupado. O bloco alocado ja volta zerado.
static unsigned int myFSBlockAlloc (void) {
	if (!myFSDisk || !myFSBitmap) return 0;

	for (unsigned int b = 0; b < myFSsb.numDataBlocks; b++) {
		unsigned char mask = (unsigned char)(1u << (b % 8u));
		unsigned int bytePos = b / 8u;

		if (myFSBitmap[bytePos] & mask) continue;

		myFSBitmap[bytePos] |= mask;
		if (myFSBitmapSectorSave (bytePos / DISK_SECTORDATASIZE) < 0) {
			myFSBitmap[bytePos] &= (unsigned char)~mask;
			return 0;
		}

		unsigned int addr = myFSsb.firstDataSector +
		                    b * myFSsb.sectorsPerBlock;
		for (unsigned int s = 0; s < myFSsb.sectorsPerBlock; s++)
			myFSZeroSector (myFSDisk, addr + s);
		return addr;
	}
	return 0;
}

static void myFSBlockFree (unsigned int blockAddr) {
	if (!myFSDisk || !myFSBitmap) return;
	if (blockAddr < myFSsb.firstDataSector) return;

	unsigned int b = (blockAddr - myFSsb.firstDataSector) /
	                 myFSsb.sectorsPerBlock;
	if (b >= myFSsb.numDataBlocks) return;

	unsigned int bytePos = b / 8u;
	myFSBitmap[bytePos] &= (unsigned char)~(1u << (b % 8u));
	myFSBitmapSectorSave (bytePos / DISK_SECTORDATASIZE);
}

static unsigned int myFSMaxInode (void) {
	return MYFS_INODE_SECTORS * inodeNumInodesPerSector();
}

static MyFSDesc *myFSGetDesc (int fd) {
	if (fd < 1 || fd > MAX_FDS) return NULL;
	return myFSDesc[fd-1].status ? &myFSDesc[fd-1] : NULL;
}

static int myFSNewDesc (Disk *d, unsigned int inumber, int type) {
	for (int fd = 0; fd < MAX_FDS; fd++)
		if (!myFSDesc[fd].status) {
			myFSDesc[fd].status = 1;
			myFSDesc[fd].type = type;
			myFSDesc[fd].d = d;
			myFSDesc[fd].inumber = inumber;
			myFSDesc[fd].pos = 0;
			return fd + 1;
		}
	return -1;
}

static void myFSFreeDesc (MyFSDesc *desc) {
	desc->status = 0;
	desc->type = 0;
	desc->d = NULL;
	desc->inumber = 0;
	desc->pos = 0;
}

// Todo arquivo tem ao menos 1 bloco, entao blocos = teto(tamanho / bloco)
static unsigned int myFSNumBlocks (Inode *i) {
	unsigned int size = inodeGetFileSize (i);
	if (size == 0) return 1;
	return (size + myFSsb.blockSize - 1) / myFSsb.blockSize;
}

// inodeAddBlock procura a extensao a partir da ultima, sem parar no fim da
// area de i-nodes. So deixa o arquivo crescer se houver i-node livre la.
static int myFSExtensionAvailable (Disk *d, Inode *i, unsigned int numBlocks) {
	if (numBlocks < inodeNumBlockAddresses()) return 1;

	unsigned int last = inodeGetNumber (i);
	unsigned int next = inodeGetNextNumber (i);
	while (next != 0) {
		if (next > myFSMaxInode()) return 0;
		Inode *ext = inodeLoad (next, d);
		if (!ext) return 0;
		last = next;
		next = inodeGetNextNumber (ext);
		free (ext);
	}

	for (unsigned int n = last + 1; n <= myFSMaxInode(); n++) {
		Inode *cand = inodeLoad (n, d);
		if (!cand) return 0;
		int livre = inodeGetBlockAddr (cand, 0) == 0;
		free (cand);
		if (livre) return 1;
	}
	return 0;
}

// O disco so le e grava setores inteiros
static int myFSBlockReadPartial (Disk *d, unsigned int base, unsigned int off,
                                 unsigned char *buf, unsigned int len) {
	if (len == 0) return 0;
	if (off + len > myFSsb.blockSize) return -1;

	unsigned int firstSec = off / DISK_SECTORDATASIZE;
	unsigned int lastSec = (off + len - 1) / DISK_SECTORDATASIZE;
	unsigned int done = 0;
	unsigned char sector[DISK_SECTORDATASIZE];

	for (unsigned int s = firstSec; s <= lastSec; s++) {
		if (diskReadSector (d, base + s, sector) < 0) return -1;

		unsigned int start = (s == firstSec) ? off % DISK_SECTORDATASIZE : 0;
		unsigned int end = (s == lastSec)
			? ((off + len) % DISK_SECTORDATASIZE == 0
			   ? DISK_SECTORDATASIZE
			   : (off + len) % DISK_SECTORDATASIZE)
			: DISK_SECTORDATASIZE;
		memcpy (buf + done, sector + start, end - start);
		done += end - start;
	}
	return 0;
}

static int myFSBlockWritePartial (Disk *d, unsigned int base, unsigned int off,
                                  const unsigned char *buf, unsigned int len) {
	if (len == 0) return 0;
	if (off + len > myFSsb.blockSize) return -1;

	unsigned int firstSec = off / DISK_SECTORDATASIZE;
	unsigned int lastSec = (off + len - 1) / DISK_SECTORDATASIZE;
	unsigned int done = 0;
	unsigned char sector[DISK_SECTORDATASIZE];

	for (unsigned int s = firstSec; s <= lastSec; s++) {
		if (diskReadSector (d, base + s, sector) < 0) return -1;

		unsigned int start = (s == firstSec) ? off % DISK_SECTORDATASIZE : 0;
		unsigned int end = (s == lastSec)
			? ((off + len) % DISK_SECTORDATASIZE == 0
			   ? DISK_SECTORDATASIZE
			   : (off + len) % DISK_SECTORDATASIZE)
			: DISK_SECTORDATASIZE;
		memcpy (sector + start, buf + done, end - start);
		if (diskWriteSector (d, base + s, sector) < 0) return -1;
		done += end - start;
	}
	return 0;
}

static int myFSReadBytes (Disk *d, Inode *i, unsigned int offset,
                          unsigned char *buf, unsigned int len) {
	unsigned int done = 0;
	while (done < len) {
		unsigned int pos = offset + done;
		unsigned int blockNum = pos / myFSsb.blockSize;
		unsigned int off = pos % myFSsb.blockSize;
		unsigned int chunk = myFSsb.blockSize - off;
		if (chunk > len - done) chunk = len - done;

		unsigned int addr = inodeGetBlockAddr (i, blockNum);
		if (!addr) return -1;
		if (myFSBlockReadPartial (d, addr, off, buf + done, chunk) < 0)
			return -1;
		done += chunk;
	}
	return 0;
}

static int myFSWriteBytes (Disk *d, Inode *i, unsigned int offset,
                           const unsigned char *buf, unsigned int len) {
	unsigned int done = 0;
	unsigned int numBlocks = myFSNumBlocks (i);
	while (done < len) {
		unsigned int pos = offset + done;
		unsigned int blockNum = pos / myFSsb.blockSize;
		unsigned int off = pos % myFSsb.blockSize;
		unsigned int chunk = myFSsb.blockSize - off;
		if (chunk > len - done) chunk = len - done;

		unsigned int addr;
		if (blockNum < numBlocks) {
			addr = inodeGetBlockAddr (i, blockNum);
			if (!addr) break;
		} else {
			if (!myFSExtensionAvailable (d, i, numBlocks))
				break;
			addr = myFSBlockAlloc();
			if (!addr) break;
			if (inodeAddBlock (i, addr) < 0) {
				myFSBlockFree (addr);
				break;
			}
			numBlocks++;
		}
		if (myFSBlockWritePartial (d, addr, off, buf + done, chunk) < 0)
			break;
		done += chunk;
	}
	return (done == 0 && len > 0) ? -1 : (int)done;
}

// I-node livre = sem bloco 0 (mesma regra da API). O 1 e a raiz.
static unsigned int myFSFreeInodeNumber (Disk *d) {
	for (unsigned int n = 2; n <= myFSMaxInode(); n++) {
		Inode *i = inodeLoad (n, d);
		if (!i) return 0;
		int livre = inodeGetBlockAddr (i, 0) == 0;
		free (i);
		if (livre) return n;
	}
	return 0;
}

static Inode *myFSCreateInode (Disk *d, unsigned int type) {
	unsigned int n = myFSFreeInodeNumber (d);
	if (!n) return NULL;

	Inode *i = inodeCreate (n, d);
	if (!i) return NULL;

	unsigned int block = myFSBlockAlloc();
	if (!block || inodeAddBlock (i, block) < 0) {
		if (block) myFSBlockFree (block);
		free (i);
		return NULL;
	}

	inodeSetFileType (i, type);
	inodeSetFileSize (i, 0);
	inodeSetOwner (i, 0);
	inodeSetGroupOwner (i, 0);
	inodeSetPermission (i, type == FILETYPE_DIR ? 0755 : 0644);
	inodeSetRefCount (i, 1);
	if (inodeSave (i) < 0) {
		free (i);
		return NULL;
	}
	return i;
}

static int myFSDirFind (Disk *d, Inode *dir, const char *name,
                        unsigned int *inodeNumber, unsigned int *index) {
	if (!dir || !name) return -1;
	unsigned int count = inodeGetFileSize (dir) / MYFS_DIRENTRY_SIZE;
	unsigned char entry[MYFS_DIRENTRY_SIZE];

	for (unsigned int k = 0; k < count; k++) {
		if (myFSReadBytes (d, dir, k * MYFS_DIRENTRY_SIZE,
		                   entry, MYFS_DIRENTRY_SIZE) < 0) return -1;
		entry[MYFS_DIRNAME_SIZE - 1] = \0;
		if (strcmp ((char *)entry, name) == 0) {
			unsigned int number = 0;
			char2ul (&entry[MYFS_DIRNAME_SIZE], &number);
			if (inodeNumber) *inodeNumber = number;
			if (index) *index = k;
			return 1;
		}
	}
	return 0;
}

static int myFSDirAdd (Disk *d, Inode *dir, const char *name,
                       unsigned int inodeNumber) {
	if (!dir || !name) return -1;
	size_t len = strlen (name);
	if (len == 0 || len > MAX_FILENAME_LENGTH || strchr (name, /)) return -1;
	if (myFSDirFind (d, dir, name, NULL, NULL) != 0) return -1;

	unsigned char entry[MYFS_DIRENTRY_SIZE];
	unsigned int size = inodeGetFileSize (dir);
	unsigned int count = size / MYFS_DIRENTRY_SIZE;
	unsigned int offset = size;
	for (unsigned int k = 0; k < count; k++) {
		if (myFSReadBytes (d, dir, k * MYFS_DIRENTRY_SIZE,
		                   entry, MYFS_DIRENTRY_SIZE) < 0) return -1;
		if (entry[0] == \0) { offset = k * MYFS_DIRENTRY_SIZE; break; }
	}

	memset (entry, 0, sizeof (entry));
	memcpy (entry, name, len);
	ul2char (inodeNumber, &entry[MYFS_DIRNAME_SIZE]);

	if (myFSWriteBytes (d, dir, offset, entry, MYFS_DIRENTRY_SIZE) !=
	    (int)MYFS_DIRENTRY_SIZE)
		return -1;
	if (offset == size) inodeSetFileSize (dir, size + MYFS_DIRENTRY_SIZE);
	return inodeSave (dir);
}

// Unlink so zera a entrada; o diretorio nao encolhe
static int myFSDirRemove (Disk *d, Inode *dir, const char *name,
                          unsigned int *inodeNumber) {
	unsigned int index = 0, number = 0;
	int found = myFSDirFind (d, dir, name, &number, &index);
	if (found != 1) return -1;

	unsigned char entry[MYFS_DIRENTRY_SIZE];
	memset (entry, 0, sizeof (entry));
	if (myFSWriteBytes (d, dir, index * MYFS_DIRENTRY_SIZE, entry,
	                    MYFS_DIRENTRY_SIZE) != (int)MYFS_DIRENTRY_SIZE)
		return -1;
	if (inodeNumber) *inodeNumber = number;
	return 0;
}

static void myFSPathNormalize (const char *path, char *out, size_t outSize) {
	size_t k = 0;
	if (!path || outSize == 0) { if (outSize) out[0] = \0; return; }
	for (const char *p = path; *p && k < outSize - 1; p++) {
		if (*p == /) {
			if (k > 0 && out[k-1] != /) out[k++] = *p;
		} else {
			out[k++] = *p;
		}
	}
	while (k > 0 && out[k-1] == /) k--;
	out[k] = \0;
}

static int myFSFileName (const char *path, char *name, size_t nameSize) {
	myFSPathNormalize (path, name, nameSize);
	if (!name[0] || strchr (name, /)) return -1;
	return 0;
}

static int myFSInodeIsOpen (Disk *d, unsigned int number) {
	for (int fd = 0; fd < MAX_FDS; fd++)
		if (myFSDesc[fd].status && myFSDesc[fd].d == d &&
		    myFSDesc[fd].inumber == number)
			return 1;
	return 0;
}

static void myFSFreeInodeTree (Inode *i) {
	unsigned int n = myFSNumBlocks (i);
	for (unsigned int b = 0; b < n; b++) {
		unsigned int addr = inodeGetBlockAddr (i, b);
		if (addr) myFSBlockFree (addr);
	}
	inodeClear (i);
}

//Funcao para verificacao se o sistema de arquivos está ocioso, ou seja,
//se nao ha quisquer descritores de arquivos em uso atualmente. Retorna
//um positivo se ocioso ou, caso contrario, 0.
int myFSIsIdle (Disk *d) {
	for (int fd = 0; fd < MAX_FDS; fd++)
		if (myFSDesc[fd].status &&
		    (!d || myFSDesc[fd].d == d))
			return 0;
	return 1;
}

//Funcao para formatacao de um disco com o novo sistema de arquivos
//com tamanho de blocos igual a blockSize. Retorna o numero total de
//blocos disponiveis no disco, se formatado com sucesso. Caso contrario,
//retorna -1.
int myFSFormat (Disk *d, unsigned int blockSize) {

	if (!d || myFSMounted) return -1;

	if (blockSize < DISK_SECTORDATASIZE ||
	    blockSize % DISK_SECTORDATASIZE != 0) return -1;

	unsigned long sectors = diskGetNumSectors (d);
	unsigned int sectorsPerBlock = blockSize / DISK_SECTORDATASIZE;
	unsigned int firstData = inodeAreaBeginSector() + MYFS_INODE_SECTORS;
	if (sectors <= firstData + 1) return -1;

	unsigned int bitmapSectors = 1;
	unsigned int numBlocks = 0;
	for (;;) {
		unsigned long freeSectors = sectors - firstData - bitmapSectors;
		if (freeSectors < sectorsPerBlock) return -1;
		numBlocks = (unsigned int)(freeSectors / sectorsPerBlock);

		unsigned int bytesNeeded = (numBlocks + 7u) / 8u;
		unsigned int need = (bytesNeeded + DISK_SECTORDATASIZE - 1u) /
		                    DISK_SECTORDATASIZE;
		if (need < 1) need = 1;
		if (need == bitmapSectors) break;
		bitmapSectors = need;
		if (bitmapSectors >= sectors - firstData) return -1;
	}

	MyFSSuperblock sb;
	sb.magic             = MYFS_MAGIC;
	sb.version           = MYFS_VERSION;
	sb.blockSize         = blockSize;
	sb.sectorsPerBlock   = sectorsPerBlock;
	sb.firstDataSector   = firstData;
	sb.numDataBlocks     = numBlocks;
	sb.bitmapStartSector = (unsigned int)(sectors - bitmapSectors);
	sb.bitmapNumSectors  = bitmapSectors;
	sb.rootInode         = 1;

	myFSZeroSector (d, MYFS_SUPERBLOCK_SECTOR);
	myFSZeroSector (d, 1);
	for (unsigned int s = sb.bitmapStartSector; s < sectors; s++)
		myFSZeroSector (d, s);
	if (myFSSuperblockWrite (d, &sb) < 0) return -1;
	if (myFSInitInodeArea (d) < 0) return -1;

	myFSDisk = d;
	myFSsb = sb;
	myFSBitmap = calloc (bitmapSectors * DISK_SECTORDATASIZE, 1);
	if (!myFSBitmap) {
		myFSDisk = NULL;
		return -1;
	}

	unsigned int rootBlock = myFSBlockAlloc();
	Inode *root = rootBlock ? inodeCreate (sb.rootInode, d) : NULL;
	int ok = root != NULL;
	if (ok) {
		inodeSetFileType (root, FILETYPE_DIR);
		inodeSetFileSize (root, 0);
		inodeSetOwner (root, 0);
		inodeSetGroupOwner (root, 0);
		inodeSetPermission (root, 0755);
		inodeSetRefCount (root, 1);
		ok = inodeAddBlock (root, rootBlock) == 0 &&
		     inodeSave (root) == 0;
		free (root);
	}

	free (myFSBitmap);
	myFSBitmap = NULL;
	myFSDisk = NULL;
	return ok ? (int)numBlocks : -1;
}

//Funcao para montagem/desmontagem do sistema de arquivos, se possível.
//Na montagem (x=1) e a chance de se fazer inicializacoes, como carregar
//o superbloco na memoria. Na desmontagem (x=0), quaisquer dados pendentes
//de gravacao devem ser persistidos no disco. Retorna um positivo se a
//montagem ou desmontagem foi bem sucedida ou, caso contrario, 0.
int myFSxMount (Disk *d, int x) {
	if (!d) return 0;

	if (x) {
		if (myFSMounted) return 0;
		MyFSSuperblock sb;
		if (myFSSuperblockRead (d, &sb) < 0) return 0;
		if (sb.magic != MYFS_MAGIC || sb.version != MYFS_VERSION) return 0;
		if (sb.sectorsPerBlock == 0 ||
		    sb.blockSize != sb.sectorsPerBlock * DISK_SECTORDATASIZE) return 0;
		if (sb.firstDataSector !=
		    inodeAreaBeginSector() + MYFS_INODE_SECTORS) return 0;
		if (sb.rootInode < 1 || sb.rootInode > myFSMaxInode()) return 0;

		if (sb.bitmapNumSectors == 0 ||
		    sb.bitmapStartSector < sb.firstDataSector ||
		    (unsigned long)sb.bitmapStartSector + sb.bitmapNumSectors >
		    diskGetNumSectors (d)) return 0;
		if ((unsigned long)sb.firstDataSector +
		    (unsigned long)sb.numDataBlocks * sb.sectorsPerBlock >
		    sb.bitmapStartSector) return 0;
		if (((unsigned long)sb.numDataBlocks + 7u) / 8u >
		    (unsigned long)sb.bitmapNumSectors * DISK_SECTORDATASIZE) return 0;

		unsigned char *bitmap = malloc (sb.bitmapNumSectors *
		                               DISK_SECTORDATASIZE);
		if (!bitmap) return 0;
		for (unsigned int n = 0; n < sb.bitmapNumSectors; n++)
			if (diskReadSector (d, sb.bitmapStartSector + n,
			                    &bitmap[n * DISK_SECTORDATASIZE]) < 0) {
				free (bitmap);
				return 0;
			}

		Inode *root = inodeLoad (sb.rootInode, d);
		if (!root || inodeGetNumber (root) != sb.rootInode ||
		    inodeGetFileType (root) != FILETYPE_DIR) {
			free (root);
			free (bitmap);
			return 0;
		}
		free (root);

		myFSsb = sb;
		myFSBitmap = bitmap;
		myFSDisk = d;
		myFSMounted = 1;
		return 1;
	}

	if (!myFSMounted || d != myFSDisk) return 0;

	for (unsigned int n = 0; n < myFSsb.bitmapNumSectors; n++)
		if (myFSBitmapSectorSave (n) < 0) return 0;
	if (myFSSuperblockWrite (d, &myFSsb) < 0) return 0;

	free (myFSBitmap);
	myFSBitmap = NULL;
	myFSDisk = NULL;
	myFSMounted = 0;
	return 1;
}

//Funcao para abertura de um arquivo, a partir do caminho especificado
//em path, no disco montado especificado em d, no modo Read/Write,
//criando o arquivo se nao existir. Retorna um descritor de arquivo,
//em caso de sucesso. Retorna -1, caso contrario.
int myFSOpen (Disk *d, const char *path) {
	if (!myFSMounted || !d || d != myFSDisk || !path) return -1;

	char name[MAX_FILENAME_LENGTH + 1];
	if (myFSFileName (path, name, sizeof (name)) < 0) return -1;

	Inode *dir = inodeLoad (myFSsb.rootInode, d);
	if (!dir) return -1;

	unsigned int number = 0;
	int r = myFSDirFind (d, dir, name, &number, NULL);

	if (r == 0) {
		Inode *file = myFSCreateInode (d, FILETYPE_REGULAR);
		if (!file) { free (dir); return -1; }
		number = inodeGetNumber (file);
		if (myFSDirAdd (d, dir, name, number) < 0) {
			myFSFreeInodeTree (file);
			free (file);
			free (dir);
			return -1;
		}
		free (file);
	} else if (r == 1) {
		Inode *file = inodeLoad (number, d);
		int ok = file && inodeGetFileType (file) == FILETYPE_REGULAR;
		free (file);
		if (!ok) { free (dir); return -1; }
	} else {
		free (dir);
		return -1;
	}
	free (dir);

	return myFSNewDesc (d, number, FILETYPE_REGULAR);
}

//Funcao para a leitura de um arquivo, a partir de um descritor de arquivo
//existente. Os dados devem ser lidos a partir da posicao atual do cursor
//e copiados para buf. Terao tamanho maximo de nbytes. Ao fim, o cursor
//deve ter posicao atualizada para que a proxima operacao ocorra a partir
//do próximo byte apos o ultimo lido. Retorna o numero de bytes
//efetivamente lidos em caso de sucesso ou -1, caso contrario.
int myFSRead (int fd, char *buf, unsigned int nbytes) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_REGULAR || !buf) return -1;

	Inode *i = inodeLoad (desc->inumber, desc->d);
	if (!i) return -1;

	unsigned int size = inodeGetFileSize (i);
	unsigned int n = 0;
	if (desc->pos < size) {
		n = nbytes;
		if (n > size - desc->pos) n = size - desc->pos;
		if (myFSReadBytes (desc->d, i, desc->pos,
		                   (unsigned char *)buf, n) < 0) {
			free (i);
			return -1;
		}
	}
	free (i);

	desc->pos += n;
	return (int)n;
}

//Funcao para a escrita de um arquivo, a partir de um descritor de arquivo
//existente. Os dados de buf sao copiados para o disco a partir da posição
//atual do cursor e terao tamanho maximo de nbytes. Ao fim, o cursor deve
//ter posicao atualizada para que a proxima operacao ocorra a partir do
//proximo byte apos o ultimo escrito. Retorna o numero de bytes
//efetivamente escritos em caso de sucesso ou -1, caso contrario
int myFSWrite (int fd, const char *buf, unsigned int nbytes) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_REGULAR || !buf) return -1;
	if (nbytes == 0) return 0;

	Inode *i = inodeLoad (desc->inumber, desc->d);
	if (!i) return -1;

	int written = myFSWriteBytes (desc->d, i, desc->pos,
	                              (const unsigned char *)buf, nbytes);
	if (written < 0) { free (i); return -1; }

	unsigned int end = desc->pos + (unsigned int)written;
	if (end > inodeGetFileSize (i))
		inodeSetFileSize (i, end);
	int ok = inodeSave (i) == 0;
	free (i);
	if (!ok) return -1;

	desc->pos = end;
	return written;
}

//Funcao para fechar um arquivo, a partir de um descritor de arquivo
//existente. Retorna 0 caso bem sucedido, ou -1 caso contrario
int myFSClose (int fd) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_REGULAR) return -1;

	Disk *d = desc->d;
	unsigned int number = desc->inumber;
	myFSFreeDesc (desc);

	if (!myFSInodeIsOpen (d, number)) {
		Inode *i = inodeLoad (number, d);
		if (!i) return -1;
		if (inodeGetRefCount (i) == 0) myFSFreeInodeTree (i); // removido enquanto aberto
		free (i);
	}
	return 0;
}

//Funcao para abertura de um diretorio, a partir do caminho
//especificado em path, no disco indicado por d, no modo Read/Write,
//criando o diretorio se nao existir. Retorna um descritor de arquivo,
//em caso de sucesso. Retorna -1, caso contrario.
int myFSOpenDir (Disk *d, const char *path) {
	if (!myFSMounted || !d || d != myFSDisk || !path) return -1;

	char temp[MAX_FILENAME_LENGTH + 1];
	myFSPathNormalize (path, temp, sizeof (temp));
	if (temp[0]) return -1;

	return myFSNewDesc (d, myFSsb.rootInode, FILETYPE_DIR);
}

//Funcao para a leitura de um diretorio, identificado por um descritor
//de arquivo existente. Os dados lidos correspondem a uma entrada de
//diretorio na posicao atual do cursor no diretorio. O nome da entrada
//e copiado para filename, como uma string terminada em \0 (max 255+1).
//O numero do inode correspondente a entrada e copiado para inumber.
//Retorna 1 se uma entrada foi lida, 0 se fim de diretorio ou -1 caso
//mal sucedido
int myFSReadDir (int fd, char *filename, unsigned int *inumber) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR || !filename || !inumber) return -1;

	Inode *dir = inodeLoad (desc->inumber, desc->d);
	if (!dir) return -1;

	unsigned int count = inodeGetFileSize (dir) / MYFS_DIRENTRY_SIZE;
	unsigned char entry[MYFS_DIRENTRY_SIZE];
	while (desc->pos < count) {
		if (myFSReadBytes (desc->d, dir, desc->pos * MYFS_DIRENTRY_SIZE,
		                   entry, MYFS_DIRENTRY_SIZE) < 0) {
			free (dir);
			return -1;
		}
		desc->pos++;
		if (entry[0] == \0) continue;

		free (dir);
		entry[MYFS_DIRNAME_SIZE - 1] = \0;
		strncpy (filename, (char *)entry, MAX_FILENAME_LENGTH);
		filename[MAX_FILENAME_LENGTH] = \0;
		char2ul (&entry[MYFS_DIRNAME_SIZE], inumber);
		return 1;
	}
	free (dir);
	return 0;
}

//Funcao para adicionar uma entrada a um diretorio, identificado por um
//descritor de arquivo existente. A nova entrada tera o nome indicado
//por filename e apontara para o numero de i-node indicado por inumber.
//Retorna 0 caso bem sucedido, ou -1 caso contrario.
int myFSLink (int fd, const char *filename, unsigned int inumber) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR || !filename) return -1;
	if (inumber == 0 || inumber > myFSMaxInode()) return -1;

	Inode *target = inodeLoad (inumber, desc->d);
	if (!target || inodeGetFileType (target) != FILETYPE_REGULAR ||
	    inodeGetBlockAddr (target, 0) == 0) {
		free (target);
		return -1;
	}

	Inode *dir = inodeLoad (desc->inumber, desc->d);
	int r = dir ? myFSDirAdd (desc->d, dir, filename, inumber) : -1;
	free (dir);

	if (r == 0) {
		inodeSetRefCount (target, inodeGetRefCount (target) + 1);
		r = inodeSave (target);
	}
	free (target);
	return r < 0 ? -1 : 0;
}

//Funcao para remover uma entrada existente em um diretorio,
//identificado por um descritor de arquivo existente. A entrada e
//identificada pelo nome indicado em filename. Retorna 0 caso bem
//sucedido, ou -1 caso contrario.
int myFSUnlink (int fd, const char *filename) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR || !filename) return -1;

	Inode *dir = inodeLoad (desc->inumber, desc->d);
	if (!dir) return -1;
	unsigned int number = 0;
	int r = myFSDirRemove (desc->d, dir, filename, &number);
	free (dir);
	if (r < 0) return -1;

	Inode *target = inodeLoad (number, desc->d);
	if (!target) return -1;
	unsigned int refs = inodeGetRefCount (target);
	if (refs > 0) refs--;
	inodeSetRefCount (target, refs);

	if (refs == 0 && number != myFSsb.rootInode &&
	    !myFSInodeIsOpen (desc->d, number))
		myFSFreeInodeTree (target);
	else
		r = inodeSave (target);
	free (target);
	return r < 0 ? -1 : 0;
}

//Funcao para fechar um diretorio, identificado por um descritor de
//arquivo existente. Retorna 0 caso bem sucedido, ou -1 caso contrario.
int myFSCloseDir (int fd) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR) return -1;
	myFSFreeDesc (desc);
	return 0;
}

//Funcao para instalar seu sistema de arquivos no S.O., registrando-o junto
//ao virtual FS (vfs). Retorna um identificador unico (slot), caso
//o sistema de arquivos tenha sido registrado com sucesso.
//Caso contrario, retorna -1
int installMyFS (void) {
	static FSInfo fsInfo;
	static char fsName[] = "MyFS";

	fsInfo.fsid  = MYFS_FSID;
	fsInfo.fsname = fsName;

	fsInfo.isidleFn   = myFSIsIdle;
	fsInfo.formatFn   = myFSFormat;
	fsInfo.xMountFn   = myFSxMount;
	fsInfo.openFn     = myFSOpen;
	fsInfo.readFn     = myFSRead;
	fsInfo.writeFn    = myFSWrite;
	fsInfo.closeFn    = myFSClose;
	fsInfo.opendirFn  = myFSOpenDir;
	fsInfo.readdirFn  = myFSReadDir;
	fsInfo.linkFn     = myFSLink;
	fsInfo.unlinkFn   = myFSUnlink;
	fsInfo.closedirFn = myFSCloseDir;

	return vfsRegisterFS (&fsInfo);
}
