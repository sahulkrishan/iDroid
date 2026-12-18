# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
def block(source, signature):
    start=source.index(signature); end=source.index("{",start)+1; depth=1
    while depth:
        depth+=(source[end]=="{")-(source[end]=="}"); end+=1
    return source[start:end]

JAVA = r'''
import java.nio.ByteBuffer;
import java.util.concurrent.*;
import java.util.concurrent.atomic.*;
public class PanelFrames {
 final Object lock=new Object(), drawLock=new Object();
 final CountDownLatch observed=new CountDownLatch(1);
 volatile boolean gpu, painting;
 final AtomicInteger copies=new AtomicInteger();
 Bitmap frame=new Bitmap(); long linkFrames; int externalWidth,externalHeight;
 Object externalHolder;
 static class Bitmap {
  static PanelFrames owner;
  static Bitmap createBitmap(int w,int h,Config c){throw new AssertionError("unexpected allocation");}
  enum Config { ARGB_8888 }
  int getWidth(){return 1;} int getHeight(){return 1;}
  void copyPixelsFromBuffer(ByteBuffer p){
   if(owner.painting) throw new AssertionError("frame mutated before canvas post");
   owner.copies.incrementAndGet();
  }
 }
 static class DisplayLink {
  static boolean onScreen(PanelFrames p){
   boolean seen=p.gpu;
   p.observed.countDown();
   return seen;
  }
 }
 int getWidth(){return 1;} int getHeight(){return 1;}
 void layoutScreen(int w,int h){}
 void draw(){synchronized(drawLock) {}}
 __METHODS__
 static void waitFor(CountDownLatch l) {
  try {if(!l.await(2,TimeUnit.SECONDS)) throw new AssertionError("fixture deadline");}
  catch(InterruptedException e){throw new AssertionError(e);}
 }
 public static void main(String[] args) throws Exception {
  for(boolean takeover:new boolean[]{false,true}) {
   PanelFrames p=new PanelFrames();Bitmap.owner=p; CountDownLatch entered=new CountDownLatch(1), release=new CountDownLatch(1), touched=new CountDownLatch(1);
   AtomicReference<Throwable> error=new AtomicReference<>();
   Thread canvas=new Thread(()->{synchronized(p.drawLock){p.painting=true;entered.countDown();waitFor(release);p.painting=false;}});
   canvas.start(); waitFor(entered);
   Thread writer=new Thread(()->{try { boolean copied=p.onFrame(1,1,ByteBuffer.allocate(4));if(copied==takeover)throw new AssertionError("GPU handoff return");}catch(Throwable e){error.set(e);}});
   writer.start(); waitFor(p.observed);
   Thread touch=new Thread(()->{synchronized(p.lock){touched.countDown();}}); touch.start();
   try {waitFor(touched);if(p.linkFrames!=0 || p.copies.get()!=0)throw new AssertionError("queued frame changed early");p.gpu=takeover;}
   finally {release.countDown();}
   writer.join(3000);canvas.join(3000);touch.join(3000);
   if(writer.isAlive()||canvas.isAlive()||touch.isAlive())throw new AssertionError("thread deadline");
   if(error.get()!=null)throw new AssertionError(error.get());
   if(p.linkFrames!=1 || (takeover && p.frame!=null))throw new AssertionError("packet counted or restored twice");
   if(p.copies.get()!=(takeover?0:1))throw new AssertionError("pixel copy count");
  }
  System.out.println("fallback frame waits for post; input and late GPU handoff: OK");
 }
}
'''

class PanelFallbackPublicationTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_real_on_frame_wait_and_handoff(self):
        source=(ROOT/"app/src/dev/idroid/panel/PanelView.java").read_text()
        methods=block(source,"private boolean skipLinkFrame(")+"\n"+block(source,"public boolean onFrame(")
        with tempfile.TemporaryDirectory() as d:
            p=Path(d); (p/"PanelFrames.java").write_text(JAVA.replace("__METHODS__",methods))
            subprocess.run(["javac","--release","8","-d",d,str(p/"PanelFrames.java")],check=True,timeout=30)
            subprocess.run(["java","-cp",d,"PanelFrames"],check=True,timeout=20)
if __name__=="__main__": unittest.main()
