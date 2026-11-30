/*
*  myfs.c - Implementacao do sistema de arquivos MyFS
*
*  Autores: SUPER_PROGRAMADORES_C
*  Projeto: Trabalho Pratico II - Sistemas Operacionais
*  Organizacao: Universidade Federal de Juiz de Fora
*  Departamento: Dep. Ciencia da Computacao
*
*  -------------------------------------------------------------------------
*  ORGANIZACAO DO MYFS NO DISCO
*  -------------------------------------------------------------------------
*
*  Setor 0 ........................ superbloco (magic, tamanho de bloco, etc.)
*  Setor 1 ........................ reservado
*  Setores 2 .. (2 + MYFS_INODE_SECTORS - 1) ... area de i-nodes (API inode.h)
*  Setores seguintes .............. blocos de dados (N setores por bloco)
*  Ultimos setores ................ mapa de bits de alocacao dos blocos
*
*  Um "endereco de bloco" guardado no i-node e' o numero do PRIMEIRO setor
*  do bloco. Assim, um bloco de 4 setores que comeca no setor 100 ocupa os
*  setores 100, 101, 102 e 103.
*
*  O diretorio e' implementado como um arquivo especial: seus dados sao
*  registros de tamanho fixo (MYFS_DIRENTRY_SIZE) contendo nome + i-node.
*  Como todos os arquivos usam a mesma API de leitura/escrita por bytes,
*  ler/escrever uma entrada de diretorio e' o mesmo que ler/escrever bytes.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "myfs.h"
#include "vfs.h"
#include "inode.h"
#include "util.h"

// ---------------------------------------------------------------------------
// Constantes do MyFS
// ---------------------------------------------------------------------------

#define MYFS_MAGIC            0x3153464Du  // "MFS1" em little-endian
#define MYFS_VERSION          1u
#define MYFS_FSID             1            // ID apresentado no menu do VFS
#define MYFS_SUPERBLOCK_SECTOR 0u
#define MYFS_INODE_SECTORS    64u          // 64 setores * 8 i-nodes = 512 inodes

// Um nome occupy ate' MAX_FILENAME_LENGTH caracteres + '\0'. Reservamos 256
// bytes para o nome e 4 bytes (unsigned int) para o numero do i-node.
#define MYFS_DIRNAME_SIZE     256u
#define MYFS_DIRENTRY_SIZE    (MYFS_DIRNAME_SIZE + sizeof (unsigned int))

// ---------------------------------------------------------------------------
// Superbloco: todos os campos sao unsigned int gravados com ul2char()/char2ul()
// ---------------------------------------------------------------------------

typedef struct {
	unsigned int magic;
	unsigned int version;
	unsigned int blockSize;          // blocos em bytes
	unsigned int sectorsPerBlock;    // quantos setores formam um bloco
	unsigned int firstDataSector;    // primeiro setor da area de dados
	unsigned int numDataBlocks;      // quantidade de blocos de dados
	unsigned int bitmapStartSector;  // primeiro setor do mapa de bits
	unsigned int bitmapNumSectors;   // quantidade de setores do mapa de bits
	unsigned int rootInode;          // numero do i-node do diretorio raiz
} MyFSSuperblock;

#define MYFS_SB_FIELDS 9

// ---------------------------------------------------------------------------
// Tabela interna de descritores de arquivo do MyFS
// ---------------------------------------------------------------------------

typedef struct {
	int status;       // 0 = livre, 1 = aberto
	int type;         // FILETYPE_REGULAR ou FILETYPE_DIR
	Disk *d;          // disco ao qual o descritor pertence
	Inode *inode;     // i-node aberto
	unsigned int pos; // cursor: byte atual (arquivo) ou entrada atual (dir.)
} MyFSDesc;

//Declaracoes globais
static MyFSDesc myFSDesc[MAX_FDS];   // iniciado com zeros (todos fechados)
static int myFSMounted = 0;          // 1 = ha' FS montado neste modulo
static Disk *myFSDisk = NULL;        // disco montado
static MyFSSuperblock myFSsb;        // copia do superbloco em memoria
static unsigned char *myFSBitmap = NULL; // copia do mapa de bits em memoria

// ---------------------------------------------------------------------------
// Prototipos das funcoes auxiliares (estaticas: nao sao externalizadas)
// ---------------------------------------------------------------------------

static void myFSZeroSector (Disk *d, unsigned long sector);
static int myFSInitInodeArea (Disk *d);
static int myFSSuperblockRead (Disk *d, MyFSSuperblock *sb);
static int myFSSuperblockWrite (Disk *d, const MyFSSuperblock *sb);
static int myFSBitmapSectorSave (unsigned int n);
static unsigned int myFSBlockAlloc (void);
static void myFSBlockFree (unsigned int blockAddr);
static unsigned int myFSMaxInode (void);

// Descritores
static MyFSDesc *myFSGetDesc (int fd);
static int myFSNewDesc (Disk *d, Inode *inode, int type);

// Cadeia de extensoes de i-node (os 8 primeiros enderecos estao no i-node
// principal; os demais ficam em i-nodes de extensao encadeados pela API)
static unsigned int myFSExtBlockCount (void);
static Inode *myFSGetExtension (Disk *d, Inode *first, unsigned int extNum);
static unsigned int myFSExtensionItem (Inode *ext, unsigned int item);
static unsigned int myFSGetBlockAddr (Disk *d, Inode *i, unsigned int blockNum);

// Leitura/escrita de bytes, atravessando blocos (e alocando quando necessario)
static int myFSBlockReadPartial (Disk *d, unsigned int base, unsigned int off,
                                 unsigned char *buf, unsigned int len);
static int myFSBlockWritePartial (Disk *d, unsigned int base, unsigned int off,
                                  const unsigned char *buf, unsigned int len);
static int myFSReadBytes (Disk *d, Inode *i, unsigned int offset,
                          unsigned char *buf, unsigned int len);
static int myFSWriteBytes (Disk *d, Inode *i, unsigned int offset,
                           const unsigned char *buf, unsigned int len);

// Criacao de i-nodes e operacoes sobre entradas de diretorio
static unsigned int myFSFreeInodeNumber (Disk *d);
static Inode *myFSCreateInode (Disk *d, unsigned int type);
static int myFSDirFind (Disk *d, Inode *dir, const char *name,
                        unsigned int *inodeNumber, unsigned int *index);
static int myFSDirAdd (Disk *d, Inode *dir, const char *name,
                       unsigned int inodeNumber);
static int myFSDirRemove (Disk *d, Inode *dir, const char *name,
                          unsigned int *inodeNumber);
static void myFSPathNormalize (const char *path, char *out, size_t outSize);
static void myFSSplitPath (const char *path, char *parent, size_t parentSize,
                           char *base, size_t baseSize);
static int myFSResolveDirPath (Disk *d, const char *path, int create,
                               Inode **out);
static int myFSInodeIsOpen (Disk *d, unsigned int number);
static void myFSFreeInodeTree (Disk *d, Inode *i);

// ---------------------------------------------------------------------------
// Funcoes auxiliares de disco / superbloco / mapa de bits
// ---------------------------------------------------------------------------

// Preenche um setor inteiro com zeros. E' usado na formatacao para apagar
// o conteudo deixado pela formatacao de baixo nivel (que preenche com espacos).
static void myFSZeroSector (Disk *d, unsigned long sector) {
	unsigned char zeros[DISK_SECTORDATASIZE];
	memset (zeros, 0, sizeof (zeros));
	diskWriteSector (d, sector, zeros);
}

// Em alguns ambientes o arquivo que simula o disco e' aberto em modo texto;
// nesse caso o byte 0x0A gravado e' expandido para 0x0D 0x0A. Para manter o
// alinhamento dos setores, os slots cujo numero contem 0x0A sao marcados como
// ocupados e nunca sao entregues por inodeFindFreeInode(). Nos demais, grava-
// mos o numero do slot com os enderecos de bloco zerados: e' exatamente o
// estado de "i-node livre" que a API inode.h espera encontrar.
static int myFSNumberHasNewline (unsigned int number) {
	for (size_t b = 0; b < sizeof (number); b++)
		if (((unsigned char *)&number)[b] == 0x0A) return 1;
	return 0;
}

static int myFSInitInodeArea (Disk *d) {
	unsigned int perSector = inodeNumInodesPerSector();
	unsigned int words = DISK_SECTORDATASIZE /
	                     (perSector * sizeof (unsigned int));
	unsigned int inodeBytes = words * sizeof (unsigned int);
	unsigned int numberWord = words - 2; // ultimos dois campos: number e next
	unsigned int max = myFSMaxInode();

	for (unsigned int sector = 0; sector < MYFS_INODE_SECTORS; sector++) {
		unsigned char buf[DISK_SECTORDATASIZE];
		memset (buf, 0, sizeof (buf));

		for (unsigned int k = 0; k < perSector; k++) {
			unsigned int n = sector * perSector + k + 1;
			if (n > max) break;
			unsigned int off = k * inodeBytes;

			if (myFSNumberHasNewline (n)) {
				// Bloco 0 diferente de zero => slot nao sera considerado livre.
				buf[off] = 1;
			} else {
				ul2char (n, &buf[off + numberWord * sizeof (unsigned int)]);
			}
		}

		if (diskWriteSector (d, inodeAreaBeginSector() + sector, buf) < 0)
			return -1;
	}
	return 0;
}

// Le o superbloco do setor 0 e converte os bytes para unsigned int.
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

// Gravacao simetrica do superbloco.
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

// Persiste um dos setores do mapa de bits (n = 0, 1, 2, ...).
static int myFSBitmapSectorSave (unsigned int n) {
	if (!myFSDisk || !myFSBitmap || n >= myFSsb.bitmapNumSectors) return -1;
	return diskWriteSector (myFSDisk,
	                        myFSsb.bitmapStartSector + n,
	                        &myFSBitmap[n * DISK_SECTORDATASIZE]);
}

// Aloca um bloco de dados. O bit 1 indica "bloco ocupado". O bloco devolvido
// ja' e' gravado em disco com todos os seus setores zerados.
static unsigned int myFSBlockAlloc (void) {
	if (!myFSDisk || !myFSBitmap) return 0;

	for (unsigned int b = 0; b < myFSsb.numDataBlocks; b++) {
		unsigned char mask = (unsigned char)(1u << (b % 8u));
		unsigned int bytePos = b / 8u;

		if (myFSBitmap[bytePos] & mask) continue;

		myFSBitmap[bytePos] |= mask;
		if (myFSBitmapSectorSave (bytePos / DISK_SECTORDATASIZE) < 0)
			return 0;

		unsigned int addr = myFSsb.firstDataSector +
		                    b * myFSsb.sectorsPerBlock;
		for (unsigned int s = 0; s < myFSsb.sectorsPerBlock; s++)
			myFSZeroSector (myFSDisk, addr + s);
		return addr;
	}
	return 0; // disco cheio
}

// Libera um bloco anteriormente alocado (usado pelo unlink).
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

// Maior numero de i-node que cabe na area reservada.
static unsigned int myFSMaxInode (void) {
	return MYFS_INODE_SECTORS * inodeNumInodesPerSector();
}

// ---------------------------------------------------------------------------
// Descritores de arquivo internos
// ---------------------------------------------------------------------------

static MyFSDesc *myFSGetDesc (int fd) {
	if (fd < 1 || fd > MAX_FDS) return NULL;
	return myFSDesc[fd-1].status ? &myFSDesc[fd-1] : NULL;
}

// Escolhe o menor descritor livre. Os descritores do VFS comecam em 1.
static int myFSNewDesc (Disk *d, Inode *inode, int type) {
	for (int fd = 0; fd < MAX_FDS; fd++)
		if (!myFSDesc[fd].status) {
			myFSDesc[fd].status = 1;
			myFSDesc[fd].type = type;
			myFSDesc[fd].d = d;
			myFSDesc[fd].inode = inode;
			myFSDesc[fd].pos = 0;
			return fd + 1;
		}
	return -1;
}

// ---------------------------------------------------------------------------
// Enderecos de bloco: os 8 primeiros ficam no i-node principal; os seguintes
// ficam em i-nodes de extensao encadeados por inodeAddBlock().
// ---------------------------------------------------------------------------

// Quantidade de enderecos de bloco em um i-node de extensao. E' derivada da
// API publica: INODE_SIZE = 512/(inodesPorSetor*sizeof(unsigned int)) e dois
// campos sao reservados para numero/next.
static unsigned int myFSExtBlockCount (void) {
	unsigned int inodeWords = DISK_SECTORDATASIZE /
		(inodeNumInodesPerSector() * sizeof (unsigned int));
	return inodeWords > 2 ? inodeWords - 2 : 0;
}

// Retorna a extNum-esima extensao (extNum >= 1) do i-node principal.
static Inode *myFSGetExtension (Disk *d, Inode *first, unsigned int extNum) {
	unsigned int next = inodeGetNextNumber (first);
	for (unsigned int e = 1; e < extNum && next; e++) {
		Inode *cur = inodeLoad (next, d);
		if (!cur) return NULL;
		next = inodeGetNextNumber (cur);
		free (cur);
	}
	return next ? inodeLoad (next, d) : NULL;
}

// Nos i-nodes de extensao, os "atributos" (itens 8 a 13) sao reaproveitados
// pela API inode.c como enderecos de bloco. Como nao ha' acesso direto ao
// vetor interno, usamos os getters publicos correspondentes a cada posicao.
static unsigned int myFSExtensionItem (Inode *ext, unsigned int item) {
	if (item < inodeNumBlockAddresses()) return inodeGetBlockAddr (ext, item);
	switch (item) {
		case 8:  return inodeGetFileType (ext);
		case 9:  return inodeGetFileSize (ext);
		case 10: return inodeGetOwner (ext);
		case 11: return inodeGetGroupOwner (ext);
		case 12: return inodeGetPermission (ext);
		case 13: return inodeGetRefCount (ext);
		default: return 0;
	}
}

// Traduz a posicao logica blockNum no arquivo para o setor inicial do bloco.
// Nao usamos inodeGetBlockAddr() para extensoes porque essa funcao pressoe
// uma cadeia completa e nao trata o caso "sem extensao" com seguranca.
static unsigned int myFSGetBlockAddr (Disk *d, Inode *i, unsigned int blockNum) {
	unsigned int direct = inodeNumBlockAddresses();
	if (blockNum < direct) return inodeGetBlockAddr (i, blockNum);

	unsigned int cap = myFSExtBlockCount();
	if (!cap) return 0;

	unsigned int extNum = 1 + (blockNum - direct) / cap;
	unsigned int item = (blockNum - direct) % cap;
	Inode *ext = myFSGetExtension (d, i, extNum);
	if (!ext) return 0;

	unsigned int addr = myFSExtensionItem (ext, item);
	free (ext);
	return addr;
}

// ---------------------------------------------------------------------------
// Leitura/escrita de um trecho dentro de UM bloco. O disco so' permite
// transferir setores inteiros, entao fazemos leitura-modificacao-escrita.
// ---------------------------------------------------------------------------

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

// Le 'len' bytes a partir de 'offset'. Um bloco sem endereco e' tratado como
// buraco e devolve zeros (nunca deve acontecer com o nosso cursor sequencial).
static int myFSReadBytes (Disk *d, Inode *i, unsigned int offset,
                          unsigned char *buf, unsigned int len) {
	unsigned int done = 0;
	while (done < len) {
		unsigned int pos = offset + done;
		unsigned int blockNum = pos / myFSsb.blockSize;
		unsigned int off = pos % myFSsb.blockSize;
		unsigned int chunk = myFSsb.blockSize - off;
		if (chunk > len - done) chunk = len - done;

		unsigned int addr = myFSGetBlockAddr (d, i, blockNum);
		if (!addr)
			memset (buf + done, 0, chunk);
		else if (myFSBlockReadPartial (d, addr, off, buf + done, chunk) < 0)
			return -1;
		done += chunk;
	}
	return 0;
}

// Escreve 'len' bytes a partir de 'offset', alocando blocos sob demanda.
static int myFSWriteBytes (Disk *d, Inode *i, unsigned int offset,
                           const unsigned char *buf, unsigned int len) {
	unsigned int done = 0;
	while (done < len) {
		unsigned int pos = offset + done;
		unsigned int blockNum = pos / myFSsb.blockSize;
		unsigned int off = pos % myFSsb.blockSize;
		unsigned int chunk = myFSsb.blockSize - off;
		if (chunk > len - done) chunk = len - done;

		unsigned int addr = myFSGetBlockAddr (d, i, blockNum);
		if (!addr) {
			addr = myFSBlockAlloc();
			if (!addr) return -1;
			if (inodeAddBlock (i, addr) < 0) {
				myFSBlockFree (addr);
				return -1;
			}
		}
		if (myFSBlockWritePartial (d, addr, off, buf + done, chunk) < 0)
			return -1;
		done += chunk;
	}
	return 0;
}

// ---------------------------------------------------------------------------
// i-nodes e entradas de diretorio
// ---------------------------------------------------------------------------

// Todo i-node criado recebe ao menos um bloco. Isso e' importante porque a
// API inodeFindFreeInode() considera livre qualquer i-node cujo bloco 0
// esteja vazio.
static unsigned int myFSFreeInodeNumber (Disk *d) {
	unsigned int n = inodeFindFreeInode (2, d); // 1 e' a raiz
	return (n > 0 && n <= myFSMaxInode()) ? n : 0;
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

// Procura 'name' no diretorio 'dir'. Retorna 1 se encontrou, 0 se nao ha'
// essa entrada e -1 em caso de erro de leitura.
static int myFSDirFind (Disk *d, Inode *dir, const char *name,
                        unsigned int *inodeNumber, unsigned int *index) {
	if (!dir || !name) return -1;
	unsigned int count = inodeGetFileSize (dir) / MYFS_DIRENTRY_SIZE;
	unsigned char entry[MYFS_DIRENTRY_SIZE];

	for (unsigned int k = 0; k < count; k++) {
		if (myFSReadBytes (d, dir, k * MYFS_DIRENTRY_SIZE,
		                   entry, MYFS_DIRENTRY_SIZE) < 0) return -1;
		entry[MYFS_DIRNAME_SIZE - 1] = '\0';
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

// Acrescenta uma entrada no fim do "arquivo" que representa o diretorio.
static int myFSDirAdd (Disk *d, Inode *dir, const char *name,
                       unsigned int inodeNumber) {
	if (!dir || !name) return -1;
	size_t len = strlen (name);
	if (len == 0 || len > MAX_FILENAME_LENGTH || strchr (name, '/')) return -1;
	if (myFSDirFind (d, dir, name, NULL, NULL) != 0) return -1; // duplicado/erro

	unsigned char entry[MYFS_DIRENTRY_SIZE];
	memset (entry, 0, sizeof (entry));
	memcpy (entry, name, len);
	ul2char (inodeNumber, &entry[MYFS_DIRNAME_SIZE]);

	unsigned int offset = inodeGetFileSize (dir);
	if (myFSWriteBytes (d, dir, offset, entry, MYFS_DIRENTRY_SIZE) < 0)
		return -1;
	inodeSetFileSize (dir, offset + MYFS_DIRENTRY_SIZE);
	return inodeSave (dir);
}

// Remove uma entrada deslocando todas as seguintes uma posicao para tras.
static int myFSDirRemove (Disk *d, Inode *dir, const char *name,
                          unsigned int *inodeNumber) {
	unsigned int index = 0, number = 0;
	int found = myFSDirFind (d, dir, name, &number, &index);
	if (found != 1) return -1;

	unsigned int count = inodeGetFileSize (dir) / MYFS_DIRENTRY_SIZE;
	unsigned char entry[MYFS_DIRENTRY_SIZE];

	for (unsigned int k = index + 1; k < count; k++) {
		if (myFSReadBytes (d, dir, k * MYFS_DIRENTRY_SIZE,
		                   entry, MYFS_DIRENTRY_SIZE) < 0) return -1;
		if (myFSWriteBytes (d, dir, (k - 1) * MYFS_DIRENTRY_SIZE,
		                    entry, MYFS_DIRENTRY_SIZE) < 0) return -1;
	}
	inodeSetFileSize (dir, (count - 1) * MYFS_DIRENTRY_SIZE);
	if (inodeSave (dir) < 0) return -1;
	if (inodeNumber) *inodeNumber = number;
	return 0;
}

// Remove '/' inicial/final e comprime '//'. Path vazio representa a raiz.
static void myFSPathNormalize (const char *path, char *out, size_t outSize) {
	size_t k = 0;
	if (!path || outSize == 0) { if (outSize) out[0] = '\0'; return; }
	for (const char *p = path; *p && k < outSize - 1; p++) {
		if (*p == '/') {
			if (k > 0 && out[k-1] != '/') out[k++] = *p;
		} else {
			out[k++] = *p;
		}
	}
	while (k > 0 && out[k-1] == '/') k--;
	out[k] = '\0';
}

static void myFSSplitPath (const char *path, char *parent, size_t parentSize,
                           char *base, size_t baseSize) {
	char temp[MAX_FILENAME_LENGTH + 1];
	myFSPathNormalize (path, temp, sizeof (temp));
	const char *last = strrchr (temp, '/');
	if (!last) {
		if (baseSize) { strncpy (base, temp, baseSize - 1); base[baseSize-1] = '\0'; }
		if (parentSize) parent[0] = '\0';
	} else {
		size_t n = (size_t)(last - temp);
		if (parentSize) {
			if (n > parentSize - 1) n = parentSize - 1;
			memcpy (parent, temp, n);
			parent[n] = '\0';
		}
		if (baseSize) { strncpy (base, last + 1, baseSize - 1); base[baseSize-1] = '\0'; }
	}
}

// Percorre um caminho a partir da raiz. Se create=1, diretorios intermediarios
// que nao existam sao criados (o menu do simulador usa /home/moreno/...).
// Retorna 1 (ok), 0 (nao encontrado) ou -1 (erro).
static int myFSResolveDirPath (Disk *d, const char *path, int create,
                               Inode **out) {
	char temp[MAX_FILENAME_LENGTH + 1];
	myFSPathNormalize (path, temp, sizeof (temp));

	Inode *cur = inodeLoad (myFSsb.rootInode, d);
	if (!cur) return -1;
	if (!temp[0]) { *out = cur; return 1; }

	char *p = temp;
	while (*p) {
		char *slash = strchr (p, '/');
		if (slash) *slash = '\0';

		unsigned int number = 0;
		int r = myFSDirFind (d, cur, p, &number, NULL);
		if (r < 0) { free (cur); return -1; }

		if (r == 0) {
			if (!create) { free (cur); return 0; }
			Inode *child = myFSCreateInode (d, FILETYPE_DIR);
			if (!child) { free (cur); return -1; }
			if (myFSDirAdd (d, cur, p, inodeGetNumber (child)) < 0) {
				free (child); free (cur); return -1;
			}
			free (child);
			r = myFSDirFind (d, cur, p, &number, NULL);
			if (r != 1) { free (cur); return -1; }
		}

		free (cur);
		cur = inodeLoad (number, d);
		if (!cur || inodeGetFileType (cur) != FILETYPE_DIR) {
			free (cur);
			return -1;
		}
		if (!slash) break;
		p = slash + 1;
	}
	*out = cur;
	return 1;
}

// Um i-node so' pode ser realmente liberado se nenhum descritor o estiver
// usando (caso contrario o ponteiro myFSDesc[].inode ficaria pendurado).
static int myFSInodeIsOpen (Disk *d, unsigned int number) {
	for (int fd = 0; fd < MAX_FDS; fd++)
		if (myFSDesc[fd].status && myFSDesc[fd].d == d &&
		    inodeGetNumber (myFSDesc[fd].inode) == number)
			return 1;
	return 0;
}

// Libera todos os blocos do arquivo e zera o i-node (inclusive extensoes).
static void myFSFreeInodeTree (Disk *d, Inode *i) {
	for (unsigned int b = 0; b < myFSsb.numDataBlocks; b++) {
		unsigned int addr = myFSGetBlockAddr (d, i, b);
		if (!addr) break;
		myFSBlockFree (addr);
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
	if (!d) return -1;

	// O bloco deve ser um numero inteiro de setores.
	if (blockSize < DISK_SECTORDATASIZE ||
	    blockSize % DISK_SECTORDATASIZE != 0) return -1;

	unsigned long sectors = diskGetNumSectors (d);
	unsigned int sectorsPerBlock = blockSize / DISK_SECTORDATASIZE;
	unsigned int firstData = inodeAreaBeginSector() + MYFS_INODE_SECTORS;
	if (sectors <= firstData + 1) return -1;

	// O tamanho do mapa de bits depende do numero de blocos, que por sua vez
	// depende do espaco ocupado pelo mapa. Algumas iteracoes bastam.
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

	// Limpa superbloco, area de i-nodes e mapa de bits. Sem isso, os bytes
	// 0x20 deixados pela formatacao de baixo nivel seriam interpretados
	// como i-nodes ocupados pela API inode.h.
	myFSZeroSector (d, MYFS_SUPERBLOCK_SECTOR);
	for (unsigned int s = 1; s < firstData; s++)
		myFSZeroSector (d, s);
	for (unsigned int s = sb.bitmapStartSector; s < sectors; s++)
		myFSZeroSector (d, s);
	if (myFSSuperblockWrite (d, &sb) < 0) return -1;
	if (myFSInitInodeArea (d) < 0) return -1;

	// Estado temporario para reutilizar myFSBlockAlloc() durante a formatacao.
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

	free (myFSBitmap);   // o mapa ja' foi gravado por myFSBlockAlloc()
	myFSBitmap = NULL;
	myFSDisk = NULL;
	return ok ? (int)numBlocks : -1;
}

//Funcao para montagem/desmontagem do sistema de arquivos, se possível.
//Na montagem (x=1) e' a chance de se fazer inicializacoes, como carregar
//o superbloco na memoria. Na desmontagem (x=0), quaisquer dados pendentes
//de gravacao devem ser persistidos no disco. Retorna um positivo se a
//montagem ou desmontagem foi bem sucedida ou, caso contrario, 0.
int myFSxMount (Disk *d, int x) {
	if (!d) return 0;

	if (x) {
		MyFSSuperblock sb;
		if (myFSSuperblockRead (d, &sb) < 0) return 0;
		if (sb.magic != MYFS_MAGIC || sb.version != MYFS_VERSION) return 0;
		if (sb.sectorsPerBlock == 0 ||
		    sb.blockSize != sb.sectorsPerBlock * DISK_SECTORDATASIZE) return 0;
		if (sb.firstDataSector !=
		    inodeAreaBeginSector() + MYFS_INODE_SECTORS) return 0;
		if (sb.rootInode < 1 || sb.rootInode > myFSMaxInode()) return 0;

		// A area de dados termina exatamente onde comeca o mapa de bits,
		// que precisa ter espaco para um bit por bloco.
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

		// Verifica se o i-node raiz existe e realmente e' um diretorio.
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

	// Desmontagem: nao ha' o que fazer se nao houvesse montagem deste disco.
	if (!myFSMounted || d != myFSDisk) return 0;

	// Persiste o mapa de bits (alterado por alocacoes/liberacoes) e o
	// superbloco (que guarda metadados do volume).
	for (unsigned int n = 0; n < myFSsb.bitmapNumSectors; n++)
		myFSBitmapSectorSave (n);
	myFSSuperblockWrite (d, &myFSsb);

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

	char parent[MAX_FILENAME_LENGTH + 1], base[MAX_FILENAME_LENGTH + 1];
	myFSSplitPath (path, parent, sizeof (parent), base, sizeof (base));
	if (!base[0]) return -1; // um arquivo nao pode ser a raiz

	Inode *dir = NULL;
	if (myFSResolveDirPath (d, parent, 1, &dir) != 1) return -1;

	unsigned int number = 0;
	int r = myFSDirFind (d, dir, base, &number, NULL);
	Inode *file = NULL;

	if (r == 0) { // arquivo novo: cria i-node e o vincula ao diretorio
		file = myFSCreateInode (d, FILETYPE_REGULAR);
		if (!file || myFSDirAdd (d, dir, base, inodeGetNumber (file)) < 0) {
			free (file);
			free (dir);
			return -1;
		}
	} else if (r == 1) { // arquivo existente
		file = inodeLoad (number, d);
		if (!file || inodeGetFileType (file) != FILETYPE_REGULAR) {
			free (file);
			free (dir);
			return -1;
		}
	} else {
		free (dir);
		return -1;
	}
	free (dir);

	int fd = myFSNewDesc (d, file, FILETYPE_REGULAR);
	if (fd < 0) free (file);
	return fd;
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

	unsigned int size = inodeGetFileSize (desc->inode);
	if (desc->pos >= size) return 0; // fim de arquivo

	unsigned int n = nbytes;
	if (n > size - desc->pos) n = size - desc->pos;
	if (myFSReadBytes (desc->d, desc->inode, desc->pos,
	                   (unsigned char *)buf, n) < 0) return -1;

	desc->pos += n; // cursor avanca ate' o byte seguinte ao ultimo lido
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

	if (myFSWriteBytes (desc->d, desc->inode, desc->pos,
	                    (const unsigned char *)buf, nbytes) < 0) return -1;

	unsigned int end = desc->pos + nbytes;
	if (end > inodeGetFileSize (desc->inode))
		inodeSetFileSize (desc->inode, end);
	if (inodeSave (desc->inode) < 0) return -1;

	desc->pos = end;
	return (int)nbytes;
}

//Funcao para fechar um arquivo, a partir de um descritor de arquivo
//existente. Retorna 0 caso bem sucedido, ou -1 caso contrario
int myFSClose (int fd) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_REGULAR) return -1;

	int result = inodeSave (desc->inode) == 0 ? 0 : -1;
	free (desc->inode);
	desc->inode = NULL;
	desc->d = NULL;
	desc->pos = 0;
	desc->type = 0;
	desc->status = 0;
	return result;
}

//Funcao para abertura de um diretorio, a partir do caminho
//especificado em path, no disco indicado por d, no modo Read/Write,
//criando o diretorio se nao existir. Retorna um descritor de arquivo,
//em caso de sucesso. Retorna -1, caso contrario.
int myFSOpenDir (Disk *d, const char *path) {
	if (!myFSMounted || !d || d != myFSDisk || !path) return -1;

	// create=1: caminhos como /home/moreno/ criam os diretorios intermedios.
	Inode *dir = NULL;
	if (myFSResolveDirPath (d, path, 1, &dir) != 1) return -1;

	int fd = myFSNewDesc (d, dir, FILETYPE_DIR);
	if (fd < 0) free (dir);
	return fd;
}

//Funcao para a leitura de um diretorio, identificado por um descritor
//de arquivo existente. Os dados lidos correspondem a uma entrada de
//diretorio na posicao atual do cursor no diretorio. O nome da entrada
//e' copiado para filename, como uma string terminada em \0 (max 255+1).
//O numero do inode correspondente 'a entrada e' copiado para inumber.
//Retorna 1 se uma entrada foi lida, 0 se fim de diretorio ou -1 caso
//mal sucedido
int myFSReadDir (int fd, char *filename, unsigned int *inumber) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR || !filename || !inumber) return -1;

	unsigned int count = inodeGetFileSize (desc->inode) / MYFS_DIRENTRY_SIZE;
	if (desc->pos >= count) return 0; // fim do diretorio

	unsigned char entry[MYFS_DIRENTRY_SIZE];
	if (myFSReadBytes (desc->d, desc->inode, desc->pos * MYFS_DIRENTRY_SIZE,
	                   entry, MYFS_DIRENTRY_SIZE) < 0) return -1;

	entry[MYFS_DIRNAME_SIZE - 1] = '\0';
	strncpy (filename, (char *)entry, MAX_FILENAME_LENGTH);
	filename[MAX_FILENAME_LENGTH] = '\0';
	char2ul (&entry[MYFS_DIRNAME_SIZE], inumber);

	desc->pos++; // proxima entrada na proxima chamada
	return 1;
}

//Funcao para adicionar uma entrada a um diretorio, identificado por um
//descritor de arquivo existente. A nova entrada tera' o nome indicado
//por filename e apontara' para o numero de i-node indicado por inumber.
//Retorna 0 caso bem sucedido, ou -1 caso contrario.
int myFSLink (int fd, const char *filename, unsigned int inumber) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR || !filename) return -1;
	if (inumber == 0 || inumber > myFSMaxInode()) return -1;

	// Verifica se o i-node apontado existe e contem um arquivo valido.
	Inode *target = inodeLoad (inumber, desc->d);
	if (!target || inodeGetFileType (target) == 0) {
		free (target);
		return -1;
	}
	free (target);

	if (myFSDirAdd (desc->d, desc->inode, filename, inumber) < 0) return -1;

	// Uma nova entrada aumenta o contador de referencias do arquivo.
	target = inodeLoad (inumber, desc->d);
	if (target) {
		inodeSetRefCount (target, inodeGetRefCount (target) + 1);
		inodeSave (target);
		free (target);
	}
	return 0;
}

//Funcao para remover uma entrada existente em um diretorio,
//identificado por um descritor de arquivo existente. A entrada e'
//identificada pelo nome indicado em filename. Retorna 0 caso bem
//sucedido, ou -1 caso contrario.
int myFSUnlink (int fd, const char *filename) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR || !filename) return -1;

	unsigned int number = 0;
	if (myFSDirRemove (desc->d, desc->inode, filename, &number) < 0) return -1;

	Inode *target = inodeLoad (number, desc->d);
	if (target) {
		unsigned int refs = inodeGetRefCount (target);
		if (refs > 0) refs--;
		inodeSetRefCount (target, refs);

		if (refs == 0 && number != myFSsb.rootInode &&
		    !myFSInodeIsOpen (desc->d, number))
			myFSFreeInodeTree (desc->d, target); // apaga blocos e i-node
		else
			inodeSave (target);
		free (target);
	}
	return 0;
}

//Funcao para fechar um diretorio, identificado por um descritor de
//arquivo existente. Retorna 0 caso bem sucedido, ou -1 caso contrario.
int myFSCloseDir (int fd) {
	MyFSDesc *desc = myFSGetDesc (fd);
	if (!desc || desc->type != FILETYPE_DIR) return -1;

	int result = inodeSave (desc->inode) == 0 ? 0 : -1;
	free (desc->inode);
	desc->inode = NULL;
	desc->d = NULL;
	desc->pos = 0;
	desc->type = 0;
	desc->status = 0;
	return result;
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
