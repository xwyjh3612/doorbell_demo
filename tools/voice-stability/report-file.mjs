import fs from 'node:fs/promises';
import {setTimeout as delay} from 'node:timers/promises';

export async function writeReport(path, report) {
 const next=path+'.next';
 await fs.writeFile(next,JSON.stringify(report,null,2));
 // Windows readers can temporarily prevent replacing the destination.
 // Keep the existing snapshot readable while retrying the atomic rename.
 for(let backoff=25;;backoff*=2){
  try{await fs.rename(next,path);return;}
  catch(error){
   if(backoff>800 || !['EPERM','EACCES','EBUSY'].includes(error.code))throw error;
   await delay(backoff);
  }
 }
}
