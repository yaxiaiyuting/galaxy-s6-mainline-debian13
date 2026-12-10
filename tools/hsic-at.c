/* hsic-at.c —— 把某个 HSIC vendor 接口当 AT 口试：原样发文本，收回复 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>
#include <linux/usb/ch9.h>

static int ufd=-1; static unsigned ep_in, ep_out; static int ifc_no;
static int bulk(unsigned ep, void *b, size_t n, unsigned ms){struct usbdevfs_bulktransfer t={ep,(unsigned)n,ms,b};return ioctl(ufd,USBDEVFS_BULK,&t);}
int main(int argc,char**argv){
  if(argc<4){fprintf(stderr,"用法: %s <usbdev> <ifc> <text>\n",argv[0]);return 2;}
  ifc_no=atoi(argv[2]); ufd=open(argv[1],O_RDWR); if(ufd<0){perror("open");return 1;}
  uint8_t desc[4096]; ssize_t n=pread(ufd,desc,sizeof desc,0); int cur=-1;
  for(ssize_t i=0;i+2<=n;){uint8_t l=desc[i],t=desc[i+1];if(l<2||i+l>n)break;
    if(t==USB_DT_INTERFACE&&l>=9)cur=desc[i+2];
    else if(t==USB_DT_ENDPOINT&&l>=7&&cur==ifc_no){uint8_t a=desc[i+2],at=desc[i+3];
      if((at&USB_ENDPOINT_XFERTYPE_MASK)==USB_ENDPOINT_XFER_BULK){if(!(a&USB_ENDPOINT_DIR_MASK)&&!ep_out)ep_out=a;else if((a&USB_ENDPOINT_DIR_MASK)&&!ep_in)ep_in=a;}}
    i+=l;}
  if(!ep_in||!ep_out){fprintf(stderr,"ifc %d 无 bulk 端点 (in=%u out=%u)\n",ifc_no,ep_in,ep_out);return 1;}
  if(ioctl(ufd,USBDEVFS_CLAIMINTERFACE,&ifc_no)<0&&errno!=EBUSY){perror("claim");return 1;}
  char buf[512]; int len=strlen(argv[3]); if(argc>4&&!strcmp(argv[4],"crlf")){snprintf(buf,sizeof buf,"%s\r\n",argv[3]);len=strlen(buf);}else{snprintf(buf,sizeof buf,"%s",argv[3]);}
  int w=bulk(ep_out,buf,len,500); printf("TX %d/%d: %s\n",w,len,argv[3]);
  uint8_t r[1024]; int got=0;
  for(int k=0;k<8;k++){int x=bulk(ep_in,r+got,sizeof(r)-got,400); if(x<=0){if(got)break;continue;} got+=x; if(got>2)break;}
  printf("RX %d:",got); for(int i=0;i<got;i++){unsigned char c=r[i]; putchar(c>=32&&c<127?c:'.');} printf("\n raw:"); for(int i=0;i<got&&i<64;i++)printf(" %02x",r[i]); printf("\n");
  ioctl(ufd,USBDEVFS_RELEASEINTERFACE,&ifc_no); close(ufd); return 0;
}
