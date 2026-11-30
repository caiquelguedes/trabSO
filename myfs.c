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
static int myFSSuperblockRead (Disk *d, MyFSSuperblock *sb);
static int myFSSuperblockWrite (Disk *d, const MyFSSuperblock *sb);
static int myFSBitmapSectorSave (unsigned int n);
static unsigned int myFSBlockAlloc (void);
static void myFSBlockFree (unsigned int blockAddr);
static unsigned int myFSMaxInode (void);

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
		ok = inodeAddBlock (root, rootBlock) == 0 && inodeSave (root) == 0;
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
		if (sb.firstDataSector < inodeAreaBeginSector() + 1) return 0;
		if (sb.rootInode < 1 || sb.rootInode > myFSMaxInode()) return 0;
		if ((unsigned long)sb.bitmapStartSector + sb.bitmapNumSectors >
		    diskGetNumSectors (d)) return 0;

		unsigned char *bitmap = malloc (sb.bitmapNumSectors *
		                               DISK_SECTORDATASIZE);
		if (!bitmap) return 0;
		for (unsigned int n = 0; n < sb.bitmapNumSectors; n++)
			if (diskReadSector (d, sb.bitmapStartSector + n,
			                    &bitmap[n * DISK_SECTORDATASIZE]) < 0) {
				free (bitmap);
				return 0;
			}

		// Verifica se o i-node raiz realmente existe no disco.
		Inode *root = inodeLoad (sb.rootInode, d);
		if (!root) {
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
	(void)d; (void)path;
	return -1;
}

//Funcao para a leitura de um arquivo, a partir de um descritor de arquivo
//existente. Os dados devem ser lidos a partir da posicao atual do cursor
//e copiados para buf. Terao tamanho maximo de nbytes. Ao fim, o cursor
//deve ter posicao atualizada para que a proxima operacao ocorra a partir
//do próximo byte apos o ultimo lido. Retorna o numero de bytes
//efetivamente lidos em caso de sucesso ou -1, caso contrario.
int myFSRead (int fd, char *buf, unsigned int nbytes) {
	(void)fd; (void)buf; (void)nbytes;
	return -1;
}

//Funcao para a escrita de um arquivo, a partir de um descritor de arquivo
//existente. Os dados de buf sao copiados para o disco a partir da posição
//atual do cursor e terao tamanho maximo de nbytes. Ao fim, o cursor deve
//ter posicao atualizada para que a proxima operacao ocorra a partir do
//proximo byte apos o ultimo escrito. Retorna o numero de bytes
//efetivamente escritos em caso de sucesso ou -1, caso contrario
int myFSWrite (int fd, const char *buf, unsigned int nbytes) {
	(void)fd; (void)buf; (void)nbytes;
	return -1;
}

//Funcao para fechar um arquivo, a partir de um descritor de arquivo
//existente. Retorna 0 caso bem sucedido, ou -1 caso contrario
int myFSClose (int fd) {
	(void)fd;
	return -1;
}

//Funcao para abertura de um diretorio, a partir do caminho
//especificado em path, no disco indicado por d, no modo Read/Write,
//criando o diretorio se nao existir. Retorna um descritor de arquivo,
//em caso de sucesso. Retorna -1, caso contrario.
int myFSOpenDir (Disk *d, const char *path) {
	(void)d; (void)path;
	return -1;
}

//Funcao para a leitura de um diretorio, identificado por um descritor
//de arquivo existente. Os dados lidos correspondem a uma entrada de
//diretorio na posicao atual do cursor no diretorio. O nome da entrada
//e' copiado para filename, como uma string terminada em \0 (max 255+1).
//O numero do inode correspondente 'a entrada e' copiado para inumber.
//Retorna 1 se uma entrada foi lida, 0 se fim de diretorio ou -1 caso
//mal sucedido
int myFSReadDir (int fd, char *filename, unsigned int *inumber) {
	(void)fd; (void)filename; (void)inumber;
	return -1;
}

//Funcao para adicionar uma entrada a um diretorio, identificado por um
//descritor de arquivo existente. A nova entrada tera' o nome indicado
//por filename e apontara' para o numero de i-node indicado por inumber.
//Retorna 0 caso bem sucedido, ou -1 caso contrario.
int myFSLink (int fd, const char *filename, unsigned int inumber) {
	(void)fd; (void)filename; (void)inumber;
	return -1;
}

//Funcao para remover uma entrada existente em um diretorio,
//identificado por um descritor de arquivo existente. A entrada e'
//identificada pelo nome indicado em filename. Retorna 0 caso bem
//sucedido, ou -1 caso contrario.
int myFSUnlink (int fd, const char *filename) {
	(void)fd; (void)filename;
	return -1;
}

//Funcao para fechar um diretorio, identificado por um descritor de
//arquivo existente. Retorna 0 caso bem sucedido, ou -1 caso contrario.
int myFSCloseDir (int fd) {
	(void)fd;
	return -1;
}

//Funcao para instalar seu sistema de arquivos no S.O., registrando-o junto
//ao virtual FS (vfs). Retorna um identificador unico (slot), caso
//o sistema de arquivos tenha sido registrado com sucesso.
//Caso contrario, retorna -1
int installMyFS (void) {
	return -1;
}
